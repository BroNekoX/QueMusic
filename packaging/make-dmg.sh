#!/usr/bin/env bash
# 打一个规范的 macOS 安装 DMG：Applications 软链 + 卷标图标 + 图标尺寸/定位布局。
# 本地与 CI（build-macos.yml）共用；产物 DMG 的签名/公证由调用方继续处理。
#
# 用法：packaging/make-dmg.sh <QueMusic.app 路径> [输出.dmg] [卷名]
#   默认输出：./<卷名>-macOS-<arch>.dmg
#
# 说明：
#   - 卷标图标用 legacy 留白圆角画布（resources/app/icon-macos-canvas-legacy.png）：
#     卷标图标不会被系统裁圆角，不能用 26+ 的全出血样式。
#   - 需要 macOS 自带的 hdiutil / sips / iconutil / osascript；SetFile 缺失时
#     跳过卷标自定义图标标志（仅影响 Finder 里卷盘自身的小图标）。
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

usage() { echo "用法: packaging/make-dmg.sh <QueMusic.app 路径> [输出.dmg] [卷名]" >&2; exit 1; }
[ $# -ge 1 ] || usage

APP_PATH="$1"
[ -d "$APP_PATH" ] || { echo "错误：找不到 .app：$APP_PATH" >&2; exit 1; }
APP_PATH="$(cd "$(dirname "$APP_PATH")" && pwd)/$(basename "$APP_PATH")"
APP_BASE="$(basename "$APP_PATH")"

VOLNAME="${3:-QueMusic}"
OUT_DMG="${2:-$PWD/${VOLNAME}-macOS-$(uname -m).dmg}"
OUT_DMG="$(mkdir -p "$(dirname "$OUT_DMG")" && cd "$(dirname "$OUT_DMG")" && pwd)/$(basename "$OUT_DMG")"

CANVAS_LEGACY="$ROOT_DIR/resources/app/icon-macos-canvas-legacy.png"
for tool in hdiutil sips iconutil osascript; do
    command -v "$tool" >/dev/null || { echo "错误：缺少 $tool（仅支持 macOS）" >&2; exit 1; }
done

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/${VOLNAME}.dmg.XXXXXX")"
RW_DMG="$TMP_DIR/rw.dmg"
MOUNT_DIR="$TMP_DIR/mnt"
mkdir -p "$MOUNT_DIR"
MOUNTED=0

cleanup() {
    if [ "$MOUNTED" = 1 ]; then
        hdiutil detach "$MOUNT_DIR" -force -quiet >/dev/null 2>&1 || true
    fi
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

# 1) 临时读写盘并挂载（挂到默认 /Volumes，Finder 的 AppleScript 才能拿到 disk；
#    -nobrowse 只是不自动弹窗口，不处理同名卷冲突，避免写错位置）
SIZE_MB=$(( $(du -sk "$APP_PATH" | cut -f1) / 1024 + 80 ))
hdiutil create -volname "$VOLNAME" -size ${SIZE_MB}m -fs "HFS+" -ov -quiet "$RW_DMG" >/dev/null
MOUNT_DIR="$(hdiutil attach "$RW_DMG" -nobrowse -noautoopen | awk -F'\t' '/\/Volumes\// {print $NF; exit}')"
if [ -z "$MOUNT_DIR" ] || [ ! -d "$MOUNT_DIR" ]; then
    echo "错误：无法确定挂载点，attach 输出解析失败" >&2
    exit 1
fi
echo "挂载点：$MOUNT_DIR"
MOUNTED=1

# 2) 内容：应用 + Applications 软链
cp -R "$APP_PATH" "$MOUNT_DIR/"
ln -s /Applications "$MOUNT_DIR/Applications"

# 3) 卷标图标：legacy 画布切 iconset → icns，再给卷根加自定义图标标志
if [ -f "$CANVAS_LEGACY" ]; then
    ICONSET="$TMP_DIR/volume.iconset"
    mkdir -p "$ICONSET"
    for size in 16 32 128 256; do
        sips -z $size $size "$CANVAS_LEGACY" --out "$ICONSET/icon_${size}x${size}.png" >/dev/null
    done
    cp "$CANVAS_LEGACY" "$ICONSET/icon_512x512.png"
    iconutil -c icns "$ICONSET" -o "$MOUNT_DIR/.VolumeIcon.icns"
    if xcrun -f SetFile >/dev/null 2>&1; then
        xcrun SetFile -a C "$MOUNT_DIR"
    else
        echo "警告：没有 SetFile，跳过卷标自定义图标标志" >&2
    fi
else
    echo "警告：缺少 $CANVAS_LEGACY，跳过卷标图标" >&2
fi

# 4) Finder 布局：窗口尺寸、图标 128px、应用居左 / Applications 居右。
#    布局失败不致命（DMG 仍然可用），只告警。
osascript >/dev/null <<EOF || echo "警告：Finder 布局失败，DMG 使用默认布局" >&2
tell application "Finder"
    tell disk "$VOLNAME"
        open
        set current view of container window to icon view
        set toolbar visible of container window to false
        set statusbar visible of container window to false
        set bounds of container window to {160, 120, 800, 520}
        set icon size of icon view options of container window to 128
        set arrangement of icon view options of container window to not arranged
        set position of item "$APP_BASE" of container window to {170, 200}
        set position of item "Applications" of container window to {470, 200}
        close
        open
        update without registering applications
        close
    end tell
end tell
EOF

# 5) 收尾：等 Finder 落盘 .DS_Store → 卸载 → 压缩成发布格式
sync
sleep 2
hdiutil detach "$MOUNT_DIR" -quiet >/dev/null
MOUNTED=0
hdiutil convert "$RW_DMG" -format UDZO -imagekey zlib-level=9 -o "$OUT_DMG" -ov -quiet >/dev/null

echo "已生成 $OUT_DMG"
