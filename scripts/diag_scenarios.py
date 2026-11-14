#!/usr/bin/env python3
"""
Run the demo scenarios (README tutorial, Steps 7-10) against a SOVD gateway and grade them.

Usage: diag_scenarios.py <base-url> [--token=TOKEN] [--out=FILE.json]
       e.g. diag_scenarios.py http://192.168.122.50:8080/sovd/v1

The demo packages must already be offered (copied into <root>/packages).
Prints one PASS/FAIL line per check and writes every response to --out.
Exit status: 0 if all checks passed, 1 otherwise.
"""
import json
import sys
import time
import urllib.error
import urllib.request

BASE = ""
TOKEN = None
RESULTS = []      # (name, ok, detail)
TRACE = []        # every request and response


def call(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(BASE + path, data=data, method=method)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    if TOKEN and method != "GET":
        req.add_header("Authorization", "Bearer " + TOKEN)
    try:
        with urllib.request.urlopen(req, timeout=25) as r:
            status, text = r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        status, text = e.code, e.read().decode("utf-8", "replace")
    except Exception as e:      # connection refused, timeout, ...
        status, text = 0, str(e)
    try:
        js = json.loads(text) if text else None
    except ValueError:
        js = text
    TRACE.append({"t": round(time.time(), 3), "method": method, "path": path, "body": body,
                  "status": status, "response": js})
    return status, js


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), detail))
    print(f"{'PASS' if ok else 'FAIL'}  {name}{'  -- ' + detail if detail and not ok else ''}", flush=True)
    return ok


def signal(app, sid):
    st, js = call("GET", f"/apps/{app}/data/{sid}")
    return js.get("data") if st == 200 and isinstance(js, dict) else None


def wait_done(pkg, timeout=40.0):
    end = time.time() + timeout
    js = None
    while time.time() < end:
        st, js = call("GET", f"/updates/{pkg}/status")
        if st == 200 and js.get("status") in ("completed", "failed"):
            return js
        time.sleep(0.5)
    return js or {}


def update(pkg, op="automated"):
    st, js = call("PUT", f"/updates/{pkg}/{op}")
    if st != 202:
        return {"status": "http-%d" % st, "error": js if isinstance(js, dict) else {"message": str(js)}}
    return wait_done(pkg)


def code_of(res):
    err = res.get("error") or {}
    return err.get("vendor_code") or err.get("error_code") or ""


def drive(speed):
    call("PUT", "/apps/vcu/data/target_speed_kph", {"data": speed})
    call("PUT", "/apps/vcu/data/gear", {"data": "D"})


def park():
    call("PUT", "/apps/vcu/data/target_speed_kph", {"data": 0})
    end = time.time() + 30
    while time.time() < end and (signal("vcu", "speed_kph") or 0) > 0.05:
        time.sleep(0.3)
    st, _ = call("PUT", "/apps/vcu/data/gear", {"data": "P"})
    end = time.time() + 3
    while time.time() < end and signal("vcu", "parked") != 1:
        time.sleep(0.1)
    return st == 204 and signal("vcu", "parked") == 1


def expect_rollback(pkg, code):
    before = call("GET", "/apps/adas/x-qnx-snapshot")[1] or {}
    res = update(pkg)
    after = call("GET", "/apps/adas/x-qnx-snapshot")[1] or {}
    ota = after.get("ota", {}) if isinstance(after, dict) else {}
    check(f"{pkg}: rolled back with {code}", res.get("status") == "failed" and code_of(res) == code,
          f"status={res.get('status')} code={code_of(res)} msg={(res.get('error') or {}).get('message')}")
    check(f"{pkg}: adas still on its previous version",
          after.get("version") == before.get("version") and after.get("slot") == before.get("slot"),
          f"before={before.get('version')}/{before.get('slot')} after={after.get('version')}/{after.get('slot')}")
    check(f"{pkg}: rollback time measured", ota.get("last_rollback_us", 0) > 0, f"ota={ota}")


def main():
    global BASE, TOKEN
    out = None
    args = []
    for a in sys.argv[1:]:
        if a.startswith("--token="):
            TOKEN = a[8:]
        elif a.startswith("--out="):
            out = a[6:]
        else:
            args.append(a)
    if len(args) != 1:
        print(__doc__)
        return 2
    BASE = args[0].rstrip("/")

    # 0. Discovery
    st, js = call("GET", "/apps")
    apps = sorted(i["id"] for i in js.get("items", [])) if st == 200 else []
    check("discovery: 4 apps", apps == ["adas", "bms", "hvac", "vcu"], f"status={st} apps={apps}")
    st, js = call("GET", "/updates")
    offered = js.get("items", []) if st == 200 else []
    check("demo packages offered", len(offered) >= 9, f"items={offered}")
    snaps = {a: (call("GET", f"/apps/{a}/x-qnx-snapshot")[1] or {}) for a in apps}
    for a, s in snaps.items():
        check(f"{a}: answering on slot {s.get('slot')}, version {s.get('version')}", "slot" in s, str(s)[:200])

    # 1. Driving: safety update blocked, comfort update allowed
    drive(40)
    time.sleep(1.5)
    res = update("bms-1.1.0")
    check("driving: bms-1.1.0 rejected (OTA-0010)", res.get("status") == "failed" and code_of(res) == "OTA-0010",
          f"{res}")
    res = update("hvac-1.1.0")
    check("driving: hvac-1.1.0 committed", res.get("status") == "completed", f"{res}")

    # 2. Parked: bms update with state handover
    check("vehicle parked", park(), f"speed={signal('vcu', 'speed_kph')} parked={signal('vcu', 'parked')}")
    soc = signal("bms", "soc_pct")
    res = update("bms-1.1.0")
    check("parked: bms-1.1.0 committed", res.get("status") == "completed", f"{res}")
    snap = call("GET", "/apps/bms/x-qnx-snapshot")[1] or {}
    check("bms runs 1.1.0 after commit", snap.get("version") == "1.1.0", f"version={snap.get('version')}")
    soc2 = signal("bms", "soc_pct")
    check("bms state handed over (SoC continues)",
          soc is not None and soc2 is not None and abs(soc2 - soc) < 2.0, f"before={soc} after={soc2}")

    # 3. Faulty adas versions: rollback
    for pkg, code in (("adas-1.1.0-segv", "OTA-0020"), ("adas-1.1.0-hang", "OTA-0021"),
                      ("adas-1.1.0-latency", "OTA-0022"), ("adas-1.1.0-leak", "OTA-0022"),
                      ("adas-1.1.0-malicious", "SEC-0001")):
        expect_rollback(pkg, code)
    for a in ("vcu", "bms", "hvac"):
        st, _ = call("GET", f"/apps/{a}/data")
        check(f"{a} unaffected by the adas updates", st == 200, f"status={st}")
    time.sleep(1.0)
    st, js = call("GET", "/apps/adas/faults")
    codes = sorted({f["code"] for f in js.get("items", [])}) if st == 200 else []
    check("adas faults stored", {"OTA-0020", "OTA-0021", "OTA-0022", "SEC-0001"} <= set(codes), f"codes={codes}")

    # 4. Package security
    res = update("hvac-1.1.0-tampered", "prepare")
    check("tampered package rejected (OTA-0002)", code_of(res) == "OTA-0002", f"{res}")
    res = update("hvac-1.0.9-old", "prepare")
    check("downgrade rejected (OTA-0003)", code_of(res) == "OTA-0003", f"{res}")

    # 5. Audit trail
    st, js = call("GET", "/x-qnx-audit")
    items = js.get("items", []) if st == 200 else []
    check("audit trail records requests with client identity",
          any(i.get("event") == "request" and "peer=" in i.get("client", "") for i in items), f"{items[:3]}")

    if out:
        with open(out, "w") as f:
            json.dump(TRACE, f, indent=1)
    failed = [r for r in RESULTS if not r[1]]
    print(f"\n{len(RESULTS) - len(failed)}/{len(RESULTS)} checks passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
