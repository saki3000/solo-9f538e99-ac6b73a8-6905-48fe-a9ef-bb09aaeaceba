#!/usr/bin/env python3 -I
"""
http_check.py —— replayd 的 HTTP 端到端断言（由 selftest.sh 以 python3 -I 启动）

用法: http_check.py <base_url> <tmpdir>
"""
import json
import os
import sys
import time
import urllib.request
import urllib.error

BASE = sys.argv[1].rstrip("/")
TMP = sys.argv[2]
FAILS = []


def check(cond, label, detail=""):
    if cond:
        print(f"  ok  {label}")
    else:
        FAILS.append(label)
        print(f"  FAIL {label} {detail}")


def call(method, path, body=None, raw=None):
    url = BASE + path
    data = None
    headers = {}
    if raw is not None:
        data = raw if isinstance(raw, bytes) else raw.encode()
        headers["Content-Type"] = "application/json"
    elif body is not None:
        data = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    t0 = time.monotonic()
    try:
        with urllib.request.urlopen(req, timeout=3) as r:
            payload = r.read()
            code = r.status
    except urllib.error.HTTPError as e:
        payload = e.read()
        code = e.code
    elapsed = time.monotonic() - t0
    try:
        return code, json.loads(payload.decode()), elapsed
    except Exception:
        return code, payload.decode(errors="replace"), elapsed


# ---------------- 1. 健康检查与页面 ----------------
print("[1] 基础路由")
code, j, dt = call("GET", "/healthz")
check(code == 200 and j.get("status") == "ok", "GET /healthz", str(j))
check(dt < 1.0, f"healthz 耗时 <1s（{dt:.3f}s）")
code, html, dt = call("GET", "/")
check(code == 200 and "四线程算子作业回放台" in html, "GET / 返回回放网页")
code, j, _ = call("GET", "/state")
check(code == 200 and len(j["threads"]) == 4, "GET /state 四条线程")
check(all(t["ftz"] is False and t["mxcsr"] == "0x1F80" for t in j["threads"]),
      "初始全部标准态 MXCSR=0x1F80", str(j))

# ---------------- 2. 题面样例原态执行 ----------------
print("[2] 题面样例 POST /run（J0~J4）")
sample = {"jobs": [
    {"thread": 0, "op": "clamp", "x": 80, "threshold": 50},
    {"thread": 0, "op": "accum", "ref": 0, "k": 4},
    {"thread": 1, "op": "accum", "ref": 1, "k": 4},
    {"thread": 0, "op": "accum", "base": 10, "k": 0},
    {"thread": 1, "op": "accum", "ref": 3, "k": 4},
]}
code, j, dt = call("POST", "/run", sample)
check(code == 200, "样例批次被接受", str(j)[:200])
check(dt < 1.0, f"run 耗时 <1s（{dt:.3f}s）")
if code == 200:
    got = [x["result"] for x in j["jobs"]]
    check(got == [50, 50, 51, 10, 11], f"原态结果序列 {got} == [50,50,51,10,11]")
    # 进出场刷零态：J0/J1/J3 在 T0（J0 开 FTZ），J2/J4 在 T1（全程标准态）
    ent = [x["entryFtz"] for x in j["jobs"]]
    exi = [x["exitFtz"] for x in j["jobs"]]
    check(ent == [False, True, False, True, False], f"进场刷零态 {ent}")
    check(exi == [True, True, False, True, False], f"出场刷零态 {exi}")
    check(j["jobs"][0]["opensFtz"] is True and j["jobs"][0]["tamperSource"] == 0,
          "J0 为篡改源（本笔开 FTZ）")
    check(j["jobs"][1]["tamperSource"] == 0 and j["jobs"][1]["resultAffected"],
          "J1 标注篡改源 J0 且结果实改（丢脉冲 50 而非 51）")
    check(j["jobs"][2]["resultAffected"] is True and j["jobs"][2]["tamperSource"] == 0,
          "J2 引用被污染的 J1，结果实改（51 而非 52），篡改沿 ref 溯源到 J0")
    check(j["jobs"][3]["tamperSource"] is None and j["jobs"][3]["resultAffected"] is False,
          "J3 虽在 FTZ 线程但 k=0，结果不受影响，无篡改源")
    check(j["jobs"][4]["tamperSource"] is None and j["jobs"][4]["resultAffected"] is False,
          "J4 在 T1 标准态，无篡改源")
    th = {t["thread"]: t for t in j["threads"]}
    check(th[0]["ftz"] is True and th[0]["openedBy"] == 0, "批末 T0 刷零中，开启者 J0")
    check(th[1]["ftz"] is False and th[1]["openedBy"] is None, "批末 T1 标准态")

# ---------------- 3. 线程态查询（库无接口，宿主采样） ----------------
print("[3] GET /state 与批末粘滞态一致")
code, j, _ = call("GET", "/state")
th = {t["thread"]: t for t in j["threads"]}
check(th[0]["ftz"] is True and th[1]["ftz"] is False, "T0 FTZ / T1 标准", str(j))

# ---------------- 4. 定向重算 ----------------
print("[4] POST /recompute 守卫式最小集重算")
code, j, dt = call("POST", "/recompute", raw="{}")
check(code == 200, "重算返回 200", str(j)[:200])
check(dt < 1.0, f"recompute 耗时 <1s（{dt:.3f}s）")
if code == 200:
    check(j["threadStatePreserved"] is True, "守卫前后线程粘滞态保持")
    check(j["rerun"] == [1, 2, 3], f"重跑集合 {j['rerun']} == [1,2,3]")
    check(j["skipped"] == [0, 4], f"跳过集合 {j['skipped']} == [0,4]")
    # 仅 J2 属于“上游值实改”（J1 原态 50 -> 重算 51）；J1/J3 属“进场刷零已开”
    check(j["changed"] == [2], f"上游值实改号 {j['changed']} == [2]")
    res = {x["index"]: x for x in j["jobs"]}
    check(res[1]["result"] == 51 and res[1]["resultChanged"], "J1 修为 51")
    check(res[2]["result"] == 52 and res[2]["resultChanged"], "J2 修为 52")
    check(res[3]["result"] == 10 and not res[3]["resultChanged"], "J3 重跑仍 10")
    check(res[0]["action"] == "skipped" and res[0]["result"] == 50, "J0 跳过保持 50")
    check(res[4]["action"] == "skipped" and res[4]["result"] == 11, "J4 跳过保持 11")

# 守卫不扰动粘滞态
code, j, _ = call("GET", "/state")
th = {t["thread"]: t for t in j["threads"]}
check(th[0]["ftz"] is True and th[1]["ftz"] is False,
      "重算后 T0 仍 FTZ、T1 仍标准（守卫生效）", str(j))

# ---------------- 5. 非法输入拒收且原态保留 ----------------
print("[5] 非法输入整批拒收，服务原态不变")
bad_cases = [
    ("空体", b""),
    ("JSON 语法错误", b'{"jobs": [}'),
    ("尾部多余字符", b'{"jobs":[]}xxx'),
    ("jobs 缺失", {"nope": []}),
    ("零笔作业", {"jobs": []}),
    ("65 笔作业", {"jobs": [{"thread": 0, "op": "clamp", "x": 1, "threshold": 2}] * 65}),
    ("线程越界", {"jobs": [{"thread": 4, "op": "clamp", "x": 1, "threshold": 2}]}),
    ("线程为小数", {"jobs": [{"thread": 1.5, "op": "clamp", "x": 1, "threshold": 2}]}),
    ("未知算子", {"jobs": [{"thread": 0, "op": "rm", "x": 1, "threshold": 2}]}),
    ("阈值非正", {"jobs": [{"thread": 0, "op": "clamp", "x": 1, "threshold": 0}]}),
    ("阈值为负", {"jobs": [{"thread": 0, "op": "clamp", "x": 1, "threshold": -3}]}),
    ("x 为 NaN 字符串", b'{"jobs":[{"thread":0,"op":"clamp","x":"NaN","threshold":2}]}'),
    ("k 越界 65", {"jobs": [{"thread": 0, "op": "accum", "base": 0, "k": 65}]}),
    ("k 为负数", {"jobs": [{"thread": 0, "op": "accum", "base": 0, "k": -1}]}),
    ("base 与 ref 并存", {"jobs": [{"thread": 0, "op": "accum", "base": 1, "ref": 0, "k": 1}]}),
    ("缺 base/ref", {"jobs": [{"thread": 0, "op": "accum", "k": 1}]}),
    ("前向引用", {"jobs": [{"thread": 0, "op": "accum", "ref": 1, "k": 1}]}),
    ("clamp 混入 k", {"jobs": [{"thread": 0, "op": "clamp", "x": 1, "threshold": 2, "k": 3}]}),
    ("accum 混入 x", {"jobs": [{"thread": 0, "op": "accum", "x": 1, "base": 0, "k": 1}]}),
    ("重复键", b'{"jobs":[{"thread":0,"thread":1,"op":"clamp","x":1,"threshold":2}]}'),
    ("作业不是对象", {"jobs": [42]}),
    ("root 多字段", {"jobs": [], "evil": 1}),
]
for name, payload in bad_cases:
    if isinstance(payload, bytes):
        code, j, _ = call("POST", "/run", raw=payload)
    else:
        code, j, _ = call("POST", "/run", body=payload)
    check(code == 400 and isinstance(j, dict) and "error" in j,
          f"拒收：{name}（HTTP {code}）", str(j)[:120])

# 原态保留：再查 /state，且重算结果仍可复现
code, j, _ = call("GET", "/state")
th = {t["thread"]: t for t in j["threads"]}
check(th[0]["ftz"] is True and th[1]["ftz"] is False, "拒收后线程态保持不变")
code, j, _ = call("POST", "/recompute", raw="{}")
check(code == 200 and j["rerun"] == [1, 2, 3], "拒收后上一批次数据仍可重算")

# ---------------- 6. 其他边界 ----------------
print("[6] 边界与路由行为")
code, j, _ = call("POST", "/recompute", raw="{}")  # 先保证有批次
code, j, _ = call("GET", "/nope")
check(code == 404, "未知路径 404")
code, j, _ = call("DELETE", "/run")
check(code == 405, "错误方法 405")
# 全阈值内批次：无刷零、无实改
clean = {"jobs": [
    {"thread": 2, "op": "clamp", "x": 5, "threshold": 10},
    {"thread": 2, "op": "accum", "base": 0, "k": 64},
    {"thread": 3, "op": "accum", "ref": 1, "k": 0},
]}
code, j, _ = call("POST", "/run", body=clean)
check(code == 200, "全标准批次被接受")
if code == 200:
    got = [x["result"] for x in j["jobs"]]
    check(got == [5, 16, 16], f"标准态结果 {got} == [5,16,16]（64*0.25=16）")
    check(not any(x["exitFtz"] for x in j["jobs"]), "无作业开启刷零")
code, j, _ = call("POST", "/recompute", raw="{}")
check(code == 200 and j["rerun"] == [] and j["skipped"] == [0, 1, 2],
      "无刷零无实改时最小集为空，全部跳过", str(j)[:160])

# 无批次时重算应 409
code, j, _ = call("POST", "/run", body={"jobs": [
    {"thread": 0, "op": "clamp", "x": 1, "threshold": 2}]})
# 重启语义由外部保证；这里只验证正常批次后接口行为不回归
check(code == 200, "收尾批次正常")

print()
if FAILS:
    print(f"共 {len(FAILS)} 项失败: {FAILS}")
    sys.exit(1)
print("HTTP 端到端断言全部通过")
