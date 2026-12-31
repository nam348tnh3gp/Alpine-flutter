package com.TGFN.alpinerunner

import android.content.Context

interface ProotLogCallback {
    fun onLog(line: String)
    fun onData(data: ByteArray)
}

class ProotLauncher {
    companion object {
        init {
            System.loadLibrary("proot_launcher")
        }

        @JvmStatic
        external fun runProot(
            prootPath: String,
            args: Array<String>,
            env: Array<String>,
            logCallback: ProotLogCallback?,
            rows: Int,
            cols: Int,
            sessionId: String
        ): Int

        @JvmStatic
        external fun writeToPty(data: ByteArray, sessionId: String): Int

        @JvmStatic
        external fun killProot(sessionId: String)

        @JvmStatic
        external fun resizePty(width: Int, height: Int, sessionId: String)

        fun launch(
            context: Context,
            prootBin: String,
            args: List<String>,
            envVars: Map<String, String>,
            rows: Int = 24,
            cols: Int = 80,
            sessionId: String = "default",
            onLog: ProotLogCallback? = null
        ): Int {
            val envArray = envVars.map { "${it.key}=${it.value}" }.toTypedArray()
            return runProot(prootBin, args.toTypedArray(), envArray, onLog, rows, cols, sessionId)
        }
    }
}
