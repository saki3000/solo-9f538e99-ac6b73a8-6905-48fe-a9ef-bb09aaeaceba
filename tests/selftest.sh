#!/usr/bin/env bash
# selftest.sh —— 一键自测驱动
#
#   用法: selftest.sh [builddir]
#
# 所有副本、逐例输出、日志都写入 mktemp 私有目录，退出即清理；
# 工作区只保留源码、构建产物与交付文档。
set -u

BUILD="${1:-./build}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d /tmp/solo-check.XXXXXXXX)"
PORT=18080
SERVER_PID=""
RC=1

cleanup() {
    if [ -n "$SERVER_PID" ] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill "$SERVER_PID" 2>/dev/null
        wait "$SERVER_PID" 2>/dev/null
    fi
    # 成功才清理；失败时保留现场便于排查
    if [ "$RC" -eq 0 ]; then rm -rf "$TMP"; else echo "（失败现场保留在 $TMP）"; fi
}
trap cleanup EXIT

echo "== 临时工作目录: $TMP"
mkdir -p "$TMP/out"

# ---------- 1. 库级单元测试（二进制编进临时目录，不污染工作区） ----------
echo
echo "== [1/3] 编译并运行 ELF 算子库单元测试"
gcc -O2 -std=c11 -D_GNU_SOURCE -Wall -Wextra \
    -o "$TMP/unit_libs" "$ROOT/tests/unit_libs.c" -ldl -lpthread -lm \
    || { echo "单元测试编译失败"; exit 1; }
"$TMP/unit_libs" "$BUILD/libclamp.so" "$BUILD/libaccum.so" \
    | tee "$TMP/out/unit_libs.log"
test "${PIPESTATUS[0]}" -eq 0 || { echo "库单元测试失败"; exit 1; }

# ---------- 2. 启动服务（选择空闲端口） ----------
echo
echo "== [2/3] 启动 replayd（私有临时运行目录）"
for p in 18080 18081 18082 18083 18084; do
    if ! { exec 3<>"/dev/tcp/127.0.0.1/$p"; } 2>/dev/null; then PORT="$p"; break; fi
    exec 3>&- 2>/dev/null || true
done
LIBDIR="$BUILD" HTML_PATH="$ROOT/web/index.html" PORT="$PORT" \
    "$BUILD/replayd" >"$TMP/out/server.log" 2>&1 &
SERVER_PID=$!

# 健康探活，最多等 3 秒
for _ in $(seq 1 30); do
    if curl -fsS "http://127.0.0.1:$PORT/healthz" >/dev/null 2>&1; then
        echo "服务已就绪: http://127.0.0.1:$PORT (pid=$SERVER_PID)"
        break
    fi
    if ! kill -0 "$SERVER_PID" 2>/dev/null; then
        echo "服务进程退出，日志："; cat "$TMP/out/server.log"; exit 1
    fi
    /bin/sleep 0.1 2>/dev/null || sleep 1
done
curl -fsS "http://127.0.0.1:$PORT/healthz" >/dev/null || { echo "服务探活失败"; exit 1; }

# ---------- 3. HTTP 端到端断言 ----------
echo
echo "== [3/3] HTTP 端到端断言（python3 -I 隔离模式）"
python3 -I "$ROOT/tests/http_check.py" "http://127.0.0.1:$PORT" "$TMP" \
    | tee "$TMP/out/http_check.log"
RC="${PIPESTATUS[0]}"

# ---------- 资源核查：64MiB 内存、1 秒/请求（请求耗时在 Python 侧断言） ----------
echo
echo "== 资源核查"
if [ -r "/proc/$SERVER_PID/status" ]; then
    awk '/VmPeak|VmHWM|VmRSS|Threads/ {print "  "$0}' "/proc/$SERVER_PID/status" \
        | tee "$TMP/out/mem.log"
    HWM_KB="$(awk '/VmHWM/ {print $2}' "/proc/$SERVER_PID/status")"
    if [ -n "$HWM_KB" ] && [ "$HWM_KB" -lt $((64 * 1024)) ]; then
        echo "  ok  峰值常驻 ${HWM_KB}KiB < 64MiB"
    else
        echo "  FAIL 峰值常驻 ${HWM_KB:-?}KiB 超过 64MiB"; RC=1
    fi
fi
echo "  服务日志: $TMP/out/server.log"

echo
if [ "$RC" -eq 0 ]; then
    echo "==== 全部自测通过（临时目录将在退出时清理） ===="
else
    echo "==== 自测失败，日志与逐例输出保留在: $TMP ===="
    echo "---- server.log ----"; cat "$TMP/out/server.log" 2>/dev/null
fi
exit "$RC"
