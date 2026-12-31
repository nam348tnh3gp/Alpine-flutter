/// Định nghĩa 1 bản phân phối Linux có thể cài qua proot.
///
/// Mỗi distro có rootfs riêng biệt tại `<filesDir>/rootfs-<id>`, nên có thể
/// cài song song nhiều distro cùng lúc mà không đụng nhau.
class Distro {
  final String id; // khớp tên thư mục rootfs: rootfs-<id>
  final String displayName;
  final String description;

  /// abi ('arm64-v8a' | 'armeabi-v7a') -> DANH SÁCH URL tải tarball trực tiếp
  /// (thử lần lượt; mirror sau là fallback khi mirror trước fail).
  /// Rỗng nếu distro cần resolve URL động (xem [alpineLatest],
  /// [lxc], [voidArchs]).
  final Map<String, List<String>> archUrls;

  /// true nếu tarball nén .tar.xz (cần XZDecoder), false = .tar.gz (gzip).
  final bool isXz;

  /// Đường dẫn (tương đối trong rootfs) dùng để nhận biết đã cài xong.
  final String markerFile;

  /// Ghi thêm vào log sau khi cài xong, nếu distro cần lưu ý gì thêm.
  final String? postInstallNote;

  /// Alpine cũng xoá dần các bản minirootfs point-release cũ khỏi mirror
  /// (vd URL trỏ cứng tới 3.19.9 sẽ 404 khi 3.19.9 bị bỏ). Vì vậy ta
  /// resolve URL động qua `latest-releases.yaml` của branch stable.
  final Map<String, AlpineLatest>? alpineLatest;

  /// Rootfs lấy từ images.linuxcontainers.org.
  final LxcImage? lxc;

  /// abi -> tên kiến trúc trong ROOTFS chính thức của Void.
  final Map<String, String>? voidArchs;

  const Distro({
    required this.id,
    required this.displayName,
    required this.description,
    required this.archUrls,
    this.isXz = false,
    required this.markerFile,
    this.postInstallNote,
    this.alpineLatest,
    this.lxc,
    this.voidArchs,
  });

  bool supportsAbi(String abi) =>
      archUrls.containsKey(abi) ||
      (alpineLatest?.containsKey(abi) ?? false) ||
      (lxc?.archs.containsKey(abi) ?? false) ||
      (voidArchs?.containsKey(abi) ?? false);
}

/// Image trên images.linuxcontainers.org (bản build mới nhất, variant default).
class LxcImage {
  final String dist;
  final String release;
  final Map<String, String> archs; // abi -> arch của LXC

  const LxcImage(this.dist, this.release, this.archs);
}

/// Cấu hình để tự dò bản Alpine minirootfs mới nhất.
///
/// LÝ DO: URL kiểu cũ
///   .../alpine/v3.19/releases/aarch64/alpine-minirootfs-3.19.9-aarch64.tar.gz
/// trỏ cứng vào 1 point-release cụ thể. Khi Alpine ra bản mới và xoá bản cũ
/// khỏi mirror, URL trả 404 → app thử tải lại nhiều lần → "bug phải tải lại
/// rootfs của Alpine". Giải pháp: đọc `latest-releases.yaml` (Alpine duy trì
/// ổn định tại mỗi branch) và lấy tên file minirootfs mới nhất.
class AlpineLatest {
  /// Nhánh stable ('latest-stable', 'v3.20', 'v3.21', ...).
  final String branch;
  /// Tên kiến trúc trong URL Alpine ('aarch64' | 'armv7' | 'x86_64' ...).
  final String arch;
  /// Loại rootfs cần tải (mặc định 'minirootfs').
  final String variant;

  const AlpineLatest({
    required this.branch,
    required this.arch,
    this.variant = 'minirootfs',
  });

  String get baseUrl =>
      'https://dl-cdn.alpinelinux.org/alpine/$branch/releases/$arch/';

  /// File YAML liệt kê các bản release mới nhất của branch.
  String get yamlUrl => '${baseUrl}latest-releases.yaml';
}

class Distros {
  /// Alpine: URL resolve động qua latest-releases.yaml → không còn 404 khi
  /// Alpine xoá point-release cũ, hết cảnh "phải tải lại rootfs".
  static const alpine = Distro(
    id: 'alpine',
    displayName: 'Alpine Linux',
    description: 'Siêu nhẹ (~8MB), dùng apk. Khởi động nhanh nhất, phù hợp '
        'máy yếu/ít bộ nhớ.',
    archUrls: {}, // resolve động qua alpineLatest
    markerFile: 'etc/alpine-release',
    alpineLatest: {
      'arm64-v8a': AlpineLatest(
        branch: 'latest-stable',
        arch: 'aarch64',
      ),
      'armeabi-v7a': AlpineLatest(
        branch: 'latest-stable',
        arch: 'armv7',
      ),
    },
  );

  static const ubuntu = Distro(
    id: 'ubuntu',
    displayName: 'Ubuntu',
    description: 'Ubuntu Base 24.04 LTS (~28MB), dùng apt. Tương thích phần '
        'mềm/tài liệu hướng dẫn rộng rãi nhất.',
    archUrls: {
      'arm64-v8a': [
        'https://cdimage.ubuntu.com/ubuntu-base/releases/24.04.4/release/ubuntu-base-24.04.4-base-arm64.tar.gz',
        'https://mirrors.ustc.edu.cn/ubuntu-cdimage/ubuntu-base/releases/24.04.4/release/ubuntu-base-24.04.4-base-arm64.tar.gz',
      ],
      'armeabi-v7a': [
        'https://cdimage.ubuntu.com/ubuntu-base/releases/24.04.4/release/ubuntu-base-24.04.4-base-armhf.tar.gz',
        'https://mirrors.ustc.edu.cn/ubuntu-cdimage/ubuntu-base/releases/24.04.4/release/ubuntu-base-24.04.4-base-armhf.tar.gz',
      ],
    },
    markerFile: 'etc/os-release',
  );

  // ✅ FIX: os.archlinuxarm.org bị lỗi SSL (chứng chỉ không khớp hostname)
  // → Android chặn kết nối HTTPS. Đổi sang mirror BFSU (chứng chỉ
  // Let's Encrypt hợp lệ), vẫn giữ đúng cấu trúc thư mục /os/.
  // Mirror dự phòng nếu BFSU gặp sự cố (xếp theo độ ổn định quan sát được):
  //   TUNA, USTC, Aliyun.
  static const arch = Distro(
    id: 'arch',
    displayName: 'Arch Linux ARM',
    description: 'Rolling release, dùng pacman. LƯU Ý: tarball chính thức '
        '~800MB+ (kèm gói kernel không dùng tới trong proot).',
    archUrls: {
      'arm64-v8a': [
        'https://mirrors.bfsu.edu.cn/archlinuxarm/os/ArchLinuxARM-aarch64-latest.tar.gz',
        'https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/os/ArchLinuxARM-aarch64-latest.tar.gz',
        'https://mirrors.ustc.edu.cn/archlinuxarm/os/ArchLinuxARM-aarch64-latest.tar.gz',
        'https://mirrors.aliyun.com/archlinuxarm/os/ArchLinuxARM-aarch64-latest.tar.gz',
      ],
      'armeabi-v7a': [
        'https://mirrors.bfsu.edu.cn/archlinuxarm/os/ArchLinuxARM-armv7-latest.tar.gz',
        'https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/os/ArchLinuxARM-armv7-latest.tar.gz',
        'https://mirrors.ustc.edu.cn/archlinuxarm/os/ArchLinuxARM-armv7-latest.tar.gz',
        'https://mirrors.aliyun.com/archlinuxarm/os/ArchLinuxARM-armv7-latest.tar.gz',
      ],
    },
    markerFile: 'etc/arch-release',
  );

  static const _arm64 = {'arm64-v8a': 'arm64'};

  static const debian = Distro(
    id: 'debian',
    displayName: 'Debian 13',
    description: 'Ổn định, dùng apt. Có cả arm64 và arm 32-bit.',
    archUrls: {},
    isXz: true,
    markerFile: 'etc/os-release',
    lxc: LxcImage('debian', 'trixie',
        {'arm64-v8a': 'arm64', 'armeabi-v7a': 'armhf'}),
  );

  static const voidLinux = Distro(
    id: 'void',
    displayName: 'Void Linux',
    description: 'Gọn nhẹ, rolling release, dùng xbps. Có arm64 và arm 32-bit.',
    archUrls: {},
    isXz: true,
    markerFile: 'etc/os-release',
    voidArchs: {'arm64-v8a': 'aarch64', 'armeabi-v7a': 'armv7l'},
  );

  static const fedora = Distro(
    id: 'fedora',
    displayName: 'Fedora 44',
    description: 'Phần mềm mới, dùng dnf. Chỉ arm64.',
    archUrls: {},
    isXz: true,
    markerFile: 'etc/os-release',
    lxc: LxcImage('fedora', '44', _arm64),
  );

  static const alma = Distro(
    id: 'almalinux',
    displayName: 'AlmaLinux 10',
    description: 'Tương thích RHEL, dùng dnf. Chỉ arm64.',
    archUrls: {},
    isXz: true,
    markerFile: 'etc/os-release',
    lxc: LxcImage('almalinux', '10', _arm64),
  );

  static const opensuse = Distro(
    id: 'opensuse',
    displayName: 'openSUSE Tumbleweed',
    description: 'Rolling release, dùng zypper. Chỉ arm64.',
    archUrls: {},
    isXz: true,
    markerFile: 'etc/os-release',
    lxc: LxcImage('opensuse', 'tumbleweed', _arm64),
  );

  static const kali = Distro(
    id: 'kali',
    displayName: 'Kali Linux',
    description: 'Dùng apt, kho công cụ bảo mật. Chỉ arm64.',
    archUrls: {},
    isXz: true,
    markerFile: 'etc/os-release',
    lxc: LxcImage('kali', 'current', _arm64),
  );

  static const all = [
    alpine, debian, ubuntu, arch, voidLinux, fedora, alma, opensuse, kali
  ];

  static Distro byId(String id) =>
      all.firstWhere((d) => d.id == id, orElse: () => alpine);
}