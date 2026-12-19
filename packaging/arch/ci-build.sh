#!/usr/bin/env bash
# ============================================================
# QueMusic - Arch Linux 包构建脚本（在 Arch 容器内以 root 运行）
#
# GitHub Actions（.github/workflows/build-arch.yml）调用；本地也可复现：
#   x86_64: docker run --rm -v "$PWD:/workspace" archlinux:base-devel \
#               bash /workspace/packaging/arch/ci-build.sh
#   aarch64: docker run --rm -v "$PWD:/workspace" menci/archlinuxarm:base-devel \
#               bash /workspace/packaging/arch/ci-build.sh
#
# 产物：/workspace/dist/quemusic-<version>-<pkgrel>-<arch>.pkg.tar.zst
# ============================================================
set -euo pipefail

WORKSPACE="${WORKSPACE:-/workspace}"
EXPECTED_ARCH="${EXPECTED_ARCH:-$(uname -m)}"
case "$EXPECTED_ARCH" in
    x86_64|aarch64) ;;
    *) echo "!! 不支持的架构: ${EXPECTED_ARCH}" >&2; exit 1 ;;
esac

die() { echo "!! $*" >&2; exit 1; }

# ---------- 0. pacman：容器里关掉内核不支持的沙箱 ----------
# 官方 Arch 镜像默认 DownloadUser=alpm + 沙箱，部分容器运行时（如 Docker 默认
# seccomp / 旧内核）会报 Landlock not supported 导致无法同步仓库。
if ! grep -q '^DisableSandboxFilesystem' /etc/pacman.conf; then
    sed -i '/^\[options\]/a DisableSandboxFilesystem\nDisableSandboxSyscalls' /etc/pacman.conf
fi

# ---------- 1. 安装系统 Qt（Arch 当前为 6.12）与构建依赖 ----------
echo "==> [1/5] 同步仓库并安装依赖（系统 Qt）..."
# 先单独刷新 keyring 再全量升级：官方镜像里的 keyring 可能落后于仓库签名。
pacman -Sy --noconfirm
pacman -S --noconfirm archlinux-keyring || true
pacman -Su --noconfirm
# 依赖清单与 packaging/arch/PKGBUILD 的 depends / makedepends 保持一致
pacman -S --noconfirm --needed \
    git cmake ninja pkgconf fakeroot \
    qt6-base qt6-declarative qt6-multimedia qt6-multimedia-ffmpeg \
    qt6-svg qt6-wayland qt6-shadertools \
    ffmpeg hicolor-icon-theme
# namcap 是静态检查辅助（E: 才拦），Arch Linux ARM 仓库不一定提供，缺了就跳过
if ! pacman -S --noconfirm --needed namcap >/dev/null 2>&1; then
    echo "!! 未安装 namcap（仓库不提供），跳过 namcap 静态检查"
fi

# ---------- 2. 准备非 root 构建用户与 makepkg 配置 ----------
# makepkg 拒绝以 root 运行；Arch Linux ARM 镜像默认 PKGEXT 是 .pkg.tar.xz，
# 这里统一改成 zstd，与 x86_64 官方包格式及 Release 命名一致。
echo "==> [2/5] 准备 makepkg（builder 用户 + zstd 包格式）..."
if ! id builder >/dev/null 2>&1; then
    useradd -m builder
fi
MAKEPKG_CONF=/tmp/makepkg.conf
cp /etc/makepkg.conf "$MAKEPKG_CONF"
sed -i "s/^PKGEXT=.*/PKGEXT='.pkg.tar.zst'/" "$MAKEPKG_CONF"
chmod 644 "$MAKEPKG_CONF"

DIST_DIR="${WORKSPACE}/dist"
rm -rf "$DIST_DIR"
mkdir -p "$DIST_DIR"
chown builder:builder "$DIST_DIR"

BUILD_BASE=/tmp/makepkg-build
rm -rf "$BUILD_BASE"
mkdir -p "$BUILD_BASE"
chown builder:builder "$BUILD_BASE"

# ---------- 3. namcap PKGBUILD + makepkg ----------
echo "==> [3/5] namcap 检查 PKGBUILD + makepkg 构建..."
cd "${WORKSPACE}/packaging/arch"

# namcap 的 E: 才算错误；W: 里「qt6-multimedia-ffmpeg / qt6-svg / qt6-wayland
# 可能不需要」是误报——它们是 Qt 运行期按插件动态加载的，不会出现在 DT_NEEDED。
if command -v namcap >/dev/null 2>&1; then
    su builder -c "cd '${WORKSPACE}/packaging/arch' && namcap PKGBUILD" \
        > /tmp/namcap-pkgbuild.log 2>&1 || true
    cat /tmp/namcap-pkgbuild.log
    if grep -qE ' E: ' /tmp/namcap-pkgbuild.log; then
        die "namcap PKGBUILD 报错"
    fi
fi

su builder -c "cd '${WORKSPACE}/packaging/arch' && \
    PKGDEST='${DIST_DIR}' BUILDDIR='${BUILD_BASE}' \
    makepkg --config '${MAKEPKG_CONF}' --noconfirm --cleanbuild"

# ---------- 4. 校验产物 ----------
echo "==> [4/5] 校验包结构 / 架构 / 依赖..."
shopt -s nullglob
PKGS=("${DIST_DIR}"/quemusic-*.pkg.tar.zst)
[ "${#PKGS[@]}" -eq 1 ] || die "期望 dist/ 下恰好 1 个包，实际 ${#PKGS[@]} 个"
PKG="${PKGS[0]}"

EXPECTED_VERSION="$(sed -n 's/^project(QueMusic VERSION \([0-9][0-9.]*\).*/\1/p' \
    "${WORKSPACE}/CMakeLists.txt" | head -n 1)"
[ -n "$EXPECTED_VERSION" ] || die "无法从 CMakeLists.txt 提取版本号"

PKGINFO="$(bsdtar -xOf "$PKG" .PKGINFO)"
PKG_ARCH="$(awk -F' = ' '$1 == "arch" { print $2; exit }' <<<"$PKGINFO")"
PKG_VER="$(awk -F' = ' '$1 == "pkgver" { print $2; exit }' <<<"$PKGINFO")"
[ "$PKG_ARCH" = "$EXPECTED_ARCH" ] || die "包架构是 ${PKG_ARCH}，期望 ${EXPECTED_ARCH}"
[[ "$PKG_VER" == "${EXPECTED_VERSION}-"* ]] \
    || die "包版本 ${PKG_VER} 与 CMakeLists.txt 版本 ${EXPECTED_VERSION} 不一致"

FILE_LIST="$(bsdtar -tf "$PKG")"
for f in \
    usr/bin/QueMusic \
    usr/share/applications/io.github.BroNekoX.QueMusic.desktop \
    usr/share/metainfo/io.github.BroNekoX.QueMusic.metainfo.xml \
    usr/share/icons/hicolor/512x512/apps/io.github.BroNekoX.QueMusic.png \
    usr/share/licenses/quemusic/LICENSE; do
    grep -qx "$f" <<<"$FILE_LIST" || die "包里缺少 ${f}"
done

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
bsdtar -xf "$PKG" -C "$TMP" usr/bin/QueMusic
MACHINE="$(readelf -h "$TMP/usr/bin/QueMusic" | awk -F: '/Machine:/ { gsub(/^[ \t]+/, "", $2); print $2 }')"
case "${EXPECTED_ARCH}:${MACHINE}" in
    x86_64:"Advanced Micro Devices X86-64"|aarch64:AArch64) ;;
    *) die "可执行文件架构是 ${MACHINE}，期望 ${EXPECTED_ARCH}" ;;
esac
if ldd "$TMP/usr/bin/QueMusic" | grep -q 'not found'; then
    ldd "$TMP/usr/bin/QueMusic" | grep 'not found' >&2
    die "可执行文件有未解析的依赖"
fi

if command -v namcap >/dev/null 2>&1; then
    namcap "$PKG" > /tmp/namcap-pkg.log 2>&1 || true
    cat /tmp/namcap-pkg.log
    if grep -qE ' E: ' /tmp/namcap-pkg.log; then
        die "namcap 包检查报错"
    fi
fi
echo "✅ 包校验通过：${PKG_VER} ${PKG_ARCH}"

# ---------- 5. 安装 + 启动冒烟 ----------
echo "==> [5/5] pacman -U 安装 + 启动冒烟..."
pacman -U --noconfirm "$PKG"
su builder -c "cd '${WORKSPACE}' && bash tests/smoke-stderr.sh /usr/bin/QueMusic 12"
pkill -x QueMusic >/dev/null 2>&1 || true

# 容器内 builder 的 uid 与宿主机 runner 不同，把产物归还给调用者，避免工作区
# 留下无写权限的目录导致后续清理失败。
if [ -n "${HOST_UID:-}" ] && [ -n "${HOST_GID:-}" ]; then
    chown -R "${HOST_UID}:${HOST_GID}" "$DIST_DIR"
fi
# builder 的 namcap/makepkg 会在 packaging/arch 下留下 src/pkg 目录，清掉免得污染工作区
rm -rf "${WORKSPACE}/packaging/arch/src" "${WORKSPACE}/packaging/arch/pkg" \
       "${WORKSPACE}/packaging/arch/"*.pkg.tar.zst "${WORKSPACE}/packaging/arch/"*.log

ls -lh "$PKG"
echo "============================================="
echo " ✅ Arch 包构建完成: $(basename "$PKG")"
echo "============================================="
