#include <jni.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <android/log.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <pthread.h>

#define LOG_TAG "ProotLauncher"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

#define MAX_SESSIONS 16

typedef struct {
    int in_use;
    int master_fd;
    pid_t child_pid;      // -1 sau khi đã waitpid (tránh kill nhầm PID tái sử dụng)
    int ref_count;
    char session_id[64];
} Session;

typedef struct {
    JNIEnv *env;
    jobject callback;
    jmethodID onLogMid;
    jmethodID onDataMid;
    const char *session_id;
} LogCtx;

static Session g_sessions[MAX_SESSIONS];
static pthread_mutex_t g_session_mutex = PTHREAD_MUTEX_INITIALIZER;

// Slot không bao giờ bị di chuyển, nên con trỏ Session* luôn hợp lệ.
static Session* acquire_session(const char *id) {
    Session *found = NULL;
    pthread_mutex_lock(&g_session_mutex);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_sessions[i].in_use && strcmp(g_sessions[i].session_id, id) == 0) {
            found = &g_sessions[i];
            found->ref_count++;
            break;
        }
    }
    pthread_mutex_unlock(&g_session_mutex);
    return found;
}

static void release_session(Session *s) {
    pthread_mutex_lock(&g_session_mutex);
    if (--s->ref_count <= 0) {
        close(s->master_fd);
        s->in_use = 0;
    }
    pthread_mutex_unlock(&g_session_mutex);
}

static Session* add_session(const char *id, int fd, pid_t pid) {
    Session *s = NULL;
    pthread_mutex_lock(&g_session_mutex);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!g_sessions[i].in_use) {
            s = &g_sessions[i];
            s->in_use = 1;
            s->master_fd = fd;
            s->child_pid = pid;
            s->ref_count = 1;
            snprintf(s->session_id, sizeof(s->session_id), "%s", id);
            break;
        }
    }
    pthread_mutex_unlock(&g_session_mutex);
    return s;
}

// Gửi tín hiệu cho cả process group (child đã setsid)
static int signal_session(Session *s, int sig) {
    int alive = 0;
    pthread_mutex_lock(&g_session_mutex);
    if (s->child_pid > 0) {
        alive = 1;
        kill(-s->child_pid, sig);
        kill(s->child_pid, sig);
    }
    pthread_mutex_unlock(&g_session_mutex);
    return alive;
}

// --- Logging ---
static void emit_log(LogCtx *ctx, const char *prefix, const char *line, size_t len) {
    if (ctx->callback == NULL || ctx->onLogMid == NULL) {
        LOGD("%s%s%.*s", ctx->session_id ? ctx->session_id : "", prefix, (int)len, line);
        return;
    }
    char buf[4200];
    int n = snprintf(buf, sizeof(buf), "[%s]%s%.*s",
                     ctx->session_id ? ctx->session_id : "",
                     prefix, (int)len, line);
    if (n < 0) return;
    jstring jline = (*ctx->env)->NewStringUTF(ctx->env, buf);
    if (jline == NULL) return;
    (*ctx->env)->CallVoidMethod(ctx->env, ctx->callback, ctx->onLogMid, jline);
    if ((*ctx->env)->ExceptionCheck(ctx->env)) {
        (*ctx->env)->ExceptionClear(ctx->env);
    }
    (*ctx->env)->DeleteLocalRef(ctx->env, jline);
}

static void emit_data(LogCtx *ctx, const char *buf, size_t len) {
    if (ctx->callback == NULL || ctx->onDataMid == NULL) return;
    jbyteArray arr = (*ctx->env)->NewByteArray(ctx->env, (jsize)len);
    if (arr == NULL) { (*ctx->env)->ExceptionClear(ctx->env); return; }
    (*ctx->env)->SetByteArrayRegion(ctx->env, arr, 0, (jsize)len, (const jbyte *)buf);
    (*ctx->env)->CallVoidMethod(ctx->env, ctx->callback, ctx->onDataMid, arr);
    if ((*ctx->env)->ExceptionCheck(ctx->env)) (*ctx->env)->ExceptionClear(ctx->env);
    (*ctx->env)->DeleteLocalRef(ctx->env, arr);
}

// ========== CÁC HÀM JNI ==========
// Package: com.TGFN.alpinerunner

JNIEXPORT jint JNICALL
Java_com_TGFN_alpinerunner_ProotLauncher_runProot(
    JNIEnv *env,
    jobject thiz,
    jstring prootPath,
    jobjectArray argsArray,
    jobjectArray envArray,
    jobject logCallback,
    jint rows,
    jint cols,
    jstring sessionId) {

    LogCtx ctx = {0};
    ctx.env = env;
    ctx.callback = logCallback;
    if (logCallback != NULL) {
        jclass cbClass = (*env)->GetObjectClass(env, logCallback);
        ctx.onLogMid = (*env)->GetMethodID(env, cbClass, "onLog", "(Ljava/lang/String;)V");
        if (ctx.onLogMid == NULL) {
            (*env)->ExceptionClear(env);
            LOGE("logCallback không có method onLog(String)");
        }
        ctx.onDataMid = (*env)->GetMethodID(env, cbClass, "onData", "([B)V");
        if (ctx.onDataMid == NULL) (*env)->ExceptionClear(env);
    }

    const char *session_id = (*env)->GetStringUTFChars(env, sessionId, NULL);
    if (session_id == NULL) {
        const char *m = "GetStringUTFChars(sessionId) thất bại";
        emit_log(&ctx, "[launcher]", m, strlen(m));
        return -1;
    }
    ctx.session_id = session_id;

    const char *proot = (*env)->GetStringUTFChars(env, prootPath, NULL);
    if (proot == NULL) {
        const char *m = "GetStringUTFChars(prootPath) thất bại";
        emit_log(&ctx, "[launcher]", m, strlen(m));
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    struct stat st;
    if (stat(proot, &st) != 0) {
        char msg[512];
        int n = snprintf(msg, sizeof(msg), "[launcher] Không tìm thấy proot binary tại '%s': %s", proot, strerror(errno));
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        (*env)->ReleaseStringUTFChars(env, prootPath, proot);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    } else if (!(st.st_mode & S_IXUSR)) {
        char msg[512];
        int n = snprintf(msg, sizeof(msg), "[launcher] '%s' thiếu quyền execute", proot);
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        (*env)->ReleaseStringUTFChars(env, prootPath, proot);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    int argc = (*env)->GetArrayLength(env, argsArray);
    char **argv = malloc((argc + 2) * sizeof(char *));
    argv[0] = strdup(proot);
    for (int i = 0; i < argc; i++) {
        jstring arg = (jstring)(*env)->GetObjectArrayElement(env, argsArray, i);
        const char *argStr = (*env)->GetStringUTFChars(env, arg, NULL);
        argv[i + 1] = strdup(argStr);
        (*env)->ReleaseStringUTFChars(env, arg, argStr);
        (*env)->DeleteLocalRef(env, arg);
    }
    argv[argc + 1] = NULL;

    int envc = (*env)->GetArrayLength(env, envArray);
    char **envp = malloc((envc + 1) * sizeof(char *));
    for (int i = 0; i < envc; i++) {
        jstring envStr = (jstring)(*env)->GetObjectArrayElement(env, envArray, i);
        const char *envStrC = (*env)->GetStringUTFChars(env, envStr, NULL);
        envp[i] = strdup(envStrC);
        (*env)->ReleaseStringUTFChars(env, envStr, envStrC);
        (*env)->DeleteLocalRef(env, envStr);
    }
    envp[envc] = NULL;

    {
        char msg[4096];
        int off = snprintf(msg, sizeof(msg), "[launcher] exec: %s", argv[0]);
        for (int i = 1; argv[i] != NULL && off < (int)sizeof(msg) - 1; i++) {
            off += snprintf(msg + off, sizeof(msg) - off, " %s", argv[i]);
        }
        emit_log(&ctx, "[launcher]", msg, (size_t)off);
        for (int i = 0; envp[i] != NULL; i++) {
            emit_log(&ctx, "[launcher][env]", envp[i], strlen(envp[i]));
        }
    }

    // --- Tạo PTY ---
    int master_fd = open("/dev/ptmx", O_RDWR | O_CLOEXEC);
    if (master_fd < 0) {
        char msg[256];
        int n = snprintf(msg, sizeof(msg), "[launcher] open(/dev/ptmx) thất bại: %s", strerror(errno));
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        (*env)->ReleaseStringUTFChars(env, prootPath, proot);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    char devname[64];
    if (grantpt(master_fd) || unlockpt(master_fd) ||
        ptsname_r(master_fd, devname, sizeof(devname)) != 0) {
        char msg[256];
        int n = snprintf(msg, sizeof(msg), "[launcher] grantpt/unlockpt/ptsname_r thất bại");
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        close(master_fd);
        (*env)->ReleaseStringUTFChars(env, prootPath, proot);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    if (rows <= 0) rows = 24;
    if (cols <= 0) cols = 80;
    struct winsize sz = {
        .ws_row = (unsigned short) rows,
        .ws_col = (unsigned short) cols,
        .ws_xpixel = (unsigned short) (cols * 8),
        .ws_ypixel = (unsigned short) (rows * 16)
    };
    ioctl(master_fd, TIOCSWINSZ, &sz);

    pid_t pid = fork();
    if (pid == 0) {
        close(master_fd);
        setsid();

        int slave_fd = open(devname, O_RDWR);
        if (slave_fd < 0) _exit(127);

        struct termios tios;
        if (tcgetattr(slave_fd, &tios) == 0) {
            tios.c_iflag |= IUTF8;
            tios.c_iflag &= ~(IXON | IXOFF);
            tios.c_lflag |= (ECHO | ICANON | ISIG | IEXTEN);
            tios.c_oflag |= (OPOST | ONLCR);
            tios.c_iflag |= (ICRNL | IXON);
            tios.c_cc[VERASE] = 127;
            tios.c_cc[VINTR] = 3;
            tios.c_cc[VQUIT] = 28;
            tios.c_cc[VSUSP] = 26;
            tcsetattr(slave_fd, TCSANOW, &tios);
        }

        dup2(slave_fd, 0);
        dup2(slave_fd, 1);
        dup2(slave_fd, 2);

        DIR *self_dir = opendir("/proc/self/fd");
        if (self_dir != NULL) {
            int self_dir_fd = dirfd(self_dir);
            struct dirent *entry;
            while ((entry = readdir(self_dir)) != NULL) {
                int fd = atoi(entry->d_name);
                if (fd > 2 && fd != self_dir_fd && fd != slave_fd) {
                    close(fd);
                }
            }
            closedir(self_dir);
        }

        if (chdir("/") != 0) {
            perror("chdir");
        }

        execve(proot, argv, envp);
        perror("execve");
        _exit(127);
    } else if (pid < 0) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "[launcher] fork thất bại: %s", strerror(errno));
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        close(master_fd);
        (*env)->ReleaseStringUTFChars(env, prootPath, proot);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    Session *self = add_session(session_id, master_fd, pid);
    if (self == NULL) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "[launcher] quá nhiều session");
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(master_fd);
        (*env)->ReleaseStringUTFChars(env, prootPath, proot);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    fcntl(master_fd, F_SETFL, O_NONBLOCK);

    // --- Vòng lặp đọc PTY, gộp cả xử lý ranh giới UTF-8 an toàn ---
    int status = 0;
    int childExited = 0;
    int exitCode = -1;
    char chunk[4096];
    ssize_t n;

    while (!childExited) {
        struct pollfd fds[1] = { { master_fd, POLLIN, 0 } };
        poll(fds, 1, 100);

        // Giới hạn số vòng để output vô hạn không chặn waitpid
        for (int i = 0; i < 64 && (n = read(master_fd, chunk, sizeof(chunk))) > 0; i++) {
            emit_data(&ctx, chunk, (size_t)n);
        }
        if (fds[0].revents & (POLLHUP | POLLERR)) usleep(10000);

        pthread_mutex_lock(&g_session_mutex);
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            self->child_pid = -1;
            childExited = 1;
        }
        pthread_mutex_unlock(&g_session_mutex);
    }

    for (int i = 0; i < 256 && (n = read(master_fd, chunk, sizeof(chunk))) > 0; i++) {
        emit_data(&ctx, chunk, (size_t)n);
    }
    release_session(self);

    if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
        if (exitCode == 127) {
            const char *m = "thoát với code 127 (không chạy được lệnh)";
            emit_log(&ctx, "[launcher]", m, strlen(m));
        }
    } else if (WIFSIGNALED(status)) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "[launcher] bị kill bởi signal %d", WTERMSIG(status));
        emit_log(&ctx, "[launcher]", msg, (size_t)n);
        exitCode = 128 + WTERMSIG(status);
    }

    (*env)->ReleaseStringUTFChars(env, prootPath, proot);
    for (int i = 0; i < argc + 1; i++) free(argv[i]);
    free(argv);
    for (int i = 0; i < envc; i++) free(envp[i]);
    free(envp);

    (*env)->ReleaseStringUTFChars(env, sessionId, session_id);

    return exitCode;
}

JNIEXPORT jint JNICALL
Java_com_TGFN_alpinerunner_ProotLauncher_writeToPty(
    JNIEnv *env,
    jobject thiz,
    jbyteArray data,
    jstring sessionId) {
    const char *session_id = (*env)->GetStringUTFChars(env, sessionId, NULL);
    if (session_id == NULL) return -1;

    Session *s = acquire_session(session_id);
    int master_fd = s ? s->master_fd : -1;
    if (!s) {
        LOGE("writeToPty: không tìm thấy session %s", session_id);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    jsize len = (*env)->GetArrayLength(env, data);
    jbyte *bytes = (*env)->GetByteArrayElements(env, data, NULL);
    if (bytes == NULL) {
        release_session(s);
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return -1;
    }

    // Ghi lặp lại cho tới khi gửi hết toàn bộ dữ liệu — tránh short-write làm mất/cắt dữ liệu
    // (đây chính là bug gây "dán text bị dính dòng" đã được sửa ở đây)
    ssize_t total_written = 0;
    int stalls = 0;
    while (total_written < len && stalls < 1000) {
        ssize_t written = write(master_fd, bytes + total_written, (size_t)(len - total_written));
        if (written < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd w = { master_fd, POLLOUT, 0 };
                if (poll(&w, 1, 5) <= 0) stalls++;
                continue;
            }
            LOGE("writeToPty: write thất bại: %s", strerror(errno));
            break;
        }
        if (written == 0) break;
        total_written += written;
        stalls = 0;
    }

    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    release_session(s);
    (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
    return (jint)total_written;
}

JNIEXPORT void JNICALL
Java_com_TGFN_alpinerunner_ProotLauncher_killProot(
    JNIEnv *env,
    jobject thiz,
    jstring sessionId) {
    const char *session_id = (*env)->GetStringUTFChars(env, sessionId, NULL);
    if (session_id == NULL) return;

    Session *s = acquire_session(session_id);
    if (s) {
        if (signal_session(s, SIGHUP)) {
            usleep(100000);
            signal_session(s, SIGTERM);
            usleep(100000);
            signal_session(s, SIGKILL);
        }
        release_session(s);
    }
    (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
}

JNIEXPORT void JNICALL
Java_com_TGFN_alpinerunner_ProotLauncher_resizePty(
    JNIEnv *env,
    jobject thiz,
    jint width,
    jint height,
    jstring sessionId) {
    const char *session_id = (*env)->GetStringUTFChars(env, sessionId, NULL);
    if (session_id == NULL) return;

    Session *s = acquire_session(session_id);
    if (!s) {
        (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
        return;
    }

    if (width <= 0) width = 80;
    if (height <= 0) height = 24;
    struct winsize sz = {
        .ws_row = (unsigned short) height,
        .ws_col = (unsigned short) width,
        .ws_xpixel = (unsigned short) (width * 8),
        .ws_ypixel = (unsigned short) (height * 16)
    };
    ioctl(s->master_fd, TIOCSWINSZ, &sz); // kernel tự gửi SIGWINCH
    release_session(s);
    (*env)->ReleaseStringUTFChars(env, sessionId, session_id);
}
