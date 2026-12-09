#!/usr/bin/env bash
# QML 单元测试：账户页「切平台 / 登录后刷新」的回归用例。
# 用法：tests/qml-account.sh            （默认找 build/ 或 $1 指定构建目录）
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${1:-}"

if [ -z "$BUILD_DIR" ]; then
    for candidate in "$ROOT/build/linux-gcc-release" "$ROOT/build" "$ROOT/build-linux"; do
        [ -f "$candidate/CMakeCache.txt" ] && BUILD_DIR="$candidate" && break
    done
fi

RUNNER=""
for candidate in "$(command -v qmltestrunner 2>/dev/null || true)" \
                 /usr/lib64/qt6/bin/qmltestrunner \
                 /usr/lib/qt6/bin/qmltestrunner \
                 "$BUILD_DIR/../Qt/6.12.1/gcc_64/bin/qmltestrunner"; do
    [ -n "$candidate" ] && [ -x "$candidate" ] && RUNNER="$candidate" && break
done

if [ -z "$RUNNER" ]; then
    echo "找不到 qmltestrunner（Qt 6 的 qtdeclarative 自带）；可用参数指定构建目录，"
    echo "或用 PATH 里的 Qt bin 目录。"
    exit 2
fi

echo "── QML 单元测试：账户页刷新（$RUNNER）──"
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}"
export QT_LOGGING_RULES="qt.qpa.*=false"

"$RUNNER" -input "$ROOT/tests/qml" 2>&1 | tail -30
status=${PIPESTATUS[0]}

if [ "$status" -eq 0 ]; then
    echo "✅ QML 单元测试通过"
else
    echo "❌ QML 单元测试失败（退出码 $status）"
fi
exit "$status"
