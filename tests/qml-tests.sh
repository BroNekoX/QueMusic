#!/usr/bin/env bash
# QML 单元测试：纯逻辑回归（分页计算、账户页刷新等）。
# 用法：tests/qml-tests.sh [构建目录]
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
RUNNER=""
for candidate in "$(command -v qmltestrunner 2>/dev/null || true)" \
                 /usr/lib64/qt6/bin/qmltestrunner \
                 /usr/lib/qt6/bin/qmltestrunner; do
    [ -n "$candidate" ] && [ -x "$candidate" ] && RUNNER="$candidate" && break
done

if [ -z "$RUNNER" ]; then
    echo "找不到 qmltestrunner（Qt 6 的 qtdeclarative 自带）"
    exit 2
fi

echo "── QML 单元测试（$RUNNER）──"
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}"
export QT_LOGGING_RULES="qt.qpa.*=false"

"$RUNNER" -input "$ROOT/tests/qml" 2>&1 | tail -40
status=${PIPESTATUS[0]}

if [ "$status" -eq 0 ]; then
    echo "✅ QML 单元测试通过"
else
    echo "❌ QML 单元测试失败（退出码 $status）"
fi
exit "$status"
