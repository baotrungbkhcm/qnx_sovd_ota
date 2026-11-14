#!/usr/bin/env python3
"""End-to-end test of sovd-gateway-sim over real sockets.

Usage: test_gateway.py <path-to-sovd-gateway-sim> <dashboard-dir> <path-to-ota-pack>
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

TOKEN = "test-token-0123456789"
failures = 0


def check(cond, what):
    global failures
    if not cond:
        failures += 1
        print(f"FAIL: {what}", file=sys.stderr)


def request(base, method, path, body=None, token=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(base + path, data=data, method=method)
    if data is not None:
        req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            raw = r.read()
            ctype = r.headers.get("Content-Type", "")
            return r.status, (json.loads(raw) if raw and "json" in ctype else raw)
    except urllib.error.HTTPError as e:
        raw = e.read()
        return e.code, (json.loads(raw) if raw else None)


def raw_exchange(port, payload, read=True):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(payload)
        if not read:
            return b""
        chunks = []
        while True:
            c = s.recv(65536)
            if not c:
                break
            chunks.append(c)
        return b"".join(chunks)


def pack(ota_pack, key, out_dir, pkg_id, app, version, secver, worker_text, window=2):
    worker = os.path.join(out_dir, f"{pkg_id}.worker")
    with open(worker, "w") as f:
        f.write(worker_text)
    subprocess.run([ota_pack, "build", f"--key={key}", f"--id={pkg_id}", f"--app={app}",
                    f"--version={version}", f"--security-version={secver}", f"--health-window={window}",
                    f"--file={worker}:ecu-worker", "-o", os.path.join(out_dir, "packages", f"{pkg_id}.vpkg")],
                   check=True, stdout=subprocess.DEVNULL)


def wait_status(base, pkg_id, timeout=10.0):
    end = time.time() + timeout
    while time.time() < end:
        st, body = request(base, "GET", f"/sovd/v1/updates/{pkg_id}/status")
        if st == 200 and body["status"] not in ("inProgress",):
            return body
        time.sleep(0.1)
    return body


def test_updates(base, ota_pack, root):
    key, pub = os.path.join(root, "ota.key"), os.path.join(root, "ota.pub")
    pack(ota_pack, key, root, "hvac-1.1.0", "hvac", "1.1.0", 1, "ECU_SIM_VERSION=1.1.0\n")
    pack(ota_pack, key, root, "adas-2.0.0-bad", "adas", "2.0.0", 1,
         "ECU_SIM_VERSION=2.0.0\nECU_SIM_INJECT=segv\nECU_SIM_INJECT_AFTER_MS=500\n", window=4)
    res = subprocess.run([ota_pack, "verify", f"--pubkey={pub}", os.path.join(root, "packages", "hvac-1.1.0.vpkg")],
                         capture_output=True, text=True)
    check(res.returncode == 0 and "OK" in res.stdout, "ota-pack verify")

    st, body = request(base, "GET", "/sovd/v1/updates")
    check(st == 200 and sorted(body["items"]) == ["adas-2.0.0-bad", "hvac-1.1.0"], f"update list {body}")
    st, body = request(base, "GET", "/sovd/v1/updates/hvac-1.1.0")
    check(st == 200 and body["updated_components"] == ["hvac"] and body["size"] > 0, "update detail")
    st, body = request(base, "GET", "/sovd/v1/updates/hvac-1.1.0/status")
    check(st == 200 and body["status"] == "pending", "initial status pending")
    st, _ = request(base, "GET", "/sovd/v1/updates/nope")
    check(st == 404, "unknown package")

    st, _ = request(base, "PUT", "/sovd/v1/updates/hvac-1.1.0/prepare")
    check(st == 401, "update needs token")
    st, body = request(base, "PUT", "/sovd/v1/updates/hvac-1.1.0/execute", token=TOKEN)
    check(st == 409 and body["error_code"] == "precondition-not-fulfilled", "execute before prepare")
    req = urllib.request.Request(base + "/sovd/v1/updates/hvac-1.1.0/prepare", method="PUT",
                                 headers={"Authorization": "Bearer " + TOKEN})
    with urllib.request.urlopen(req, timeout=5) as r:
        check(r.status == 202 and r.headers["Location"] == "/sovd/v1/updates/hvac-1.1.0/status", "prepare 202 + Location")
    body = wait_status(base, "hvac-1.1.0")
    check(body["phase"] == "prepare" and body["status"] == "completed", f"prepared {body}")

    # hvac is a comfort function: updated while the vehicle is still moving.
    st, _ = request(base, "PUT", "/sovd/v1/updates/hvac-1.1.0/execute", token=TOKEN)
    check(st == 202, "execute accepted")
    body = wait_status(base, "hvac-1.1.0")
    check(body["phase"] == "execute" and body["status"] == "completed", f"hvac committed {body}")
    st, snap = request(base, "GET", "/sovd/v1/apps/hvac/x-qnx-snapshot")
    check(snap["version"] == "1.1.0" and snap["slot"] == "B" and snap["ota"]["active_slot"] == "B"
          and snap["ota"]["commits"] == 1, f"hvac snapshot after commit {snap.get('ota')}")

    # adas is safety relevant: rejected while driving.
    st, _ = request(base, "PUT", "/sovd/v1/updates/adas-2.0.0-bad/automated", token=TOKEN)
    check(st == 202, "automated accepted")
    body = wait_status(base, "adas-2.0.0-bad")
    check(body["status"] == "failed" and body["error"]["error_code"] == "precondition-not-fulfilled",
          f"adas rejected while driving {body}")

    # Park, then the faulty adas version crashes in its trial and is rolled back.
    request(base, "PUT", "/sovd/v1/apps/vcu/data/gear", {"data": "N"}, TOKEN)
    end = time.time() + 15
    while time.time() < end and request(base, "GET", "/sovd/v1/apps/vcu/data/speed_kph")[1]["data"] > 0.05:
        time.sleep(0.2)
    st, _ = request(base, "PUT", "/sovd/v1/apps/vcu/data/gear", {"data": "P"}, TOKEN)
    check(st == 204, "park")
    # "parked" is computed by the vcu in its next cycle.
    end = time.time() + 2
    while time.time() < end and request(base, "GET", "/sovd/v1/apps/vcu/data/parked")[1]["data"] != 1:
        time.sleep(0.05)
    st, _ = request(base, "PUT", "/sovd/v1/updates/adas-2.0.0-bad/automated", token=TOKEN)
    check(st == 202, "automated accepted when parked")
    body = wait_status(base, "adas-2.0.0-bad")
    check(body["status"] == "failed" and body["error"].get("vendor_code") == "OTA-0020", f"adas rolled back {body}")
    st, snap = request(base, "GET", "/sovd/v1/apps/adas/x-qnx-snapshot")
    check(st == 200 and snap["slot"] == "A" and snap["ota"]["state"] == "rolled_back"
          and snap["ota"]["last_event"]["code"] == "OTA-0020", f"adas back on slot A {snap.get('ota')}")
    time.sleep(0.7)     # gateway monitor tick turns the OTA event into a stored fault
    st, faults = request(base, "GET", "/sovd/v1/apps/adas/faults")
    codes = {f["code"]: f for f in faults["items"]}
    check("OTA-0020" in codes and codes["OTA-0020"]["status"]["confirmedDTC"], f"OTA fault stored {list(codes)}")

    # A version that tries to kill other functions is caught from its own log and rolled back.
    pack(ota_pack, key, root, "adas-2.0.1-mal", "adas", "2.0.1", 1,
         "ECU_SIM_VERSION=2.0.1\nECU_SIM_INJECT=malicious\nECU_SIM_INJECT_AFTER_MS=300\n", window=4)
    st, _ = request(base, "PUT", "/sovd/v1/updates/adas-2.0.1-mal/automated", token=TOKEN)
    check(st == 202, "malicious update accepted")
    body = wait_status(base, "adas-2.0.1-mal")
    check(body["status"] == "failed" and body["error"].get("vendor_code") == "SEC-0001", f"malicious rolled back {body}")
    st, snap = request(base, "GET", "/sovd/v1/apps/adas/x-qnx-snapshot")
    check(snap["slot"] == "A" and snap["version"] != "2.0.1", f"adas still on old version {snap.get('version')}")
    time.sleep(0.7)
    st, faults = request(base, "GET", "/sovd/v1/apps/adas/faults")
    check("SEC-0001" in {f["code"] for f in faults["items"]}, "security fault stored")

    # Audit trail: who triggered the update and how it ended.
    st, audit = request(base, "GET", "/sovd/v1/x-qnx-audit")
    events = [(r["event"], r["update"], r["result"]) for r in audit["items"]]
    check(st == 200 and ("failed", "adas-2.0.1-mal", "SEC-0001") in events
          and ("committed", "hvac-1.1.0", "OK") in events, f"audit outcomes {events[:6]}")
    req_rec = next(r for r in audit["items"] if r["event"] == "request" and r["update"] == "adas-2.0.1-mal")
    check(req_rec["client"] == "peer=127.0.0.1 auth=token" and req_rec["result"] == "automated",
          f"audit client {req_rec}")

    # Tampered package (one byte flipped in the payload).
    path = os.path.join(root, "packages", "hvac-1.2.0.vpkg")
    pack(ota_pack, key, root, "hvac-1.2.0", "hvac", "1.2.0", 1, "ECU_SIM_VERSION=1.2.0\n")
    data = bytearray(open(path, "rb").read())
    i = data.find(b"ECU_SIM_VERSION=1.2.0")
    data[i + 16] ^= 1
    open(path, "wb").write(bytes(data))
    request(base, "PUT", "/sovd/v1/updates/hvac-1.2.0/prepare", token=TOKEN)
    body = wait_status(base, "hvac-1.2.0")
    check(body["status"] == "failed" and body["error"].get("vendor_code") == "OTA-0002", f"tampered package {body}")


def main():
    exe, www, ota_pack = sys.argv[1], sys.argv[2], sys.argv[3]
    root = tempfile.mkdtemp(prefix="sovd-e2e-")
    os.makedirs(os.path.join(root, "packages"))
    subprocess.run([ota_pack, "keygen", os.path.join(root, "ota.key"), os.path.join(root, "ota.pub")],
                   check=True, stdout=subprocess.DEVNULL)
    with open(os.path.join(root, "ota.key")) as kf:
        key = kf.read()
    again = subprocess.run([ota_pack, "keygen", os.path.join(root, "ota.key"), os.path.join(root, "ota2.pub")],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    with open(os.path.join(root, "ota.key")) as kf:
        check(again.returncode != 0 and kf.read() == key, "keygen must not overwrite an existing key")
    check(not os.path.exists(os.path.join(root, "ota2.pub")), "keygen wrote a public key for a refused key")
    token_file = os.path.join(root, "token")
    with open(token_file, "w") as tf:
        tf.write(TOKEN + "\n")
    proc = subprocess.Popen([exe, "--port=0", "--tick-ms=100", f"--www={www}",
                             f"--token-file={token_file}", "--cors=*",
                             f"--ota-root={root}", f"--ota-pubkey={os.path.join(root, 'ota.pub')}"],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    try:
        line = proc.stdout.readline()
        port = int(line.split("listening on port ")[1].split(",")[0])
        base = f"http://127.0.0.1:{port}"

        st, body = request(base, "GET", "/sovd/v1/apps")
        check(st == 200 and [a["id"] for a in body["items"]] == ["adas", "bms", "hvac", "vcu"], "app discovery")

        st, body = request(base, "GET", "/sovd/v1/apps/bms/x-qnx-snapshot")
        check(st == 200 and body["criticality"] == "safety" and "soc_pct" in body["signals"], "bms snapshot")
        st, body = request(base, "GET", "/sovd/v1/apps/hvac/x-qnx-snapshot")
        check(st == 200 and body["criticality"] == "comfort", "hvac comfort criticality from config")

        # Writes need the token.
        st, _ = request(base, "PUT", "/sovd/v1/apps/vcu/data/gear", {"data": "D"})
        check(st == 401, "write without token rejected")
        st, _ = request(base, "PUT", "/sovd/v1/apps/vcu/data/target_speed_kph", {"data": 60}, TOKEN)
        check(st == 204, "set target speed")
        st, _ = request(base, "PUT", "/sovd/v1/apps/vcu/data/gear", {"data": "D"}, TOKEN)
        check(st == 204, "gear D")
        time.sleep(1.5)
        st, body = request(base, "GET", "/sovd/v1/apps/vcu/data/speed_kph")
        check(st == 200 and body["data"] > 5, f"vehicle accelerates (speed={body})")
        st, body = request(base, "PUT", "/sovd/v1/apps/vcu/data/gear", {"data": "P"}, TOKEN)
        check(st == 409 and body["error_code"] == "precondition-not-fulfilled", "park interlock while moving")
        st, _ = request(base, "PUT", "/sovd/v1/apps/vcu/data/speed_kph", {"data": 1}, TOKEN)
        check(st == 403, "read-only signal")
        st, _ = request(base, "PUT", "/sovd/v1/apps/hvac/data/target_temp_c", {"data": 99}, TOKEN)
        check(st == 400, "out of range")

        st, body = request(base, "GET", "/sovd/v1/apps/vcu/logs/entries?severity=warn")
        msgs = [e["msg"] for e in body["items"]] if st == 200 else []
        check(any("gear=0 rejected" in m for m in msgs) and all(e["severity"] == "warn" for e in body["items"]),
              f"warn log of rejection ({msgs})")

        st, body = request(base, "GET", "/sovd/v1/components/hpc/data/num_cpus")
        check(st == 200 and body["data"] >= 1, "component data")
        st, body = request(base, "GET", "/sovd/version-info")
        check(st == 200 and body["sovd_info"][0]["vendor_info"]["backend"] == "simulation", "version-info")

        # Dashboard is served.
        st, body = request(base, "GET", "/")
        check(st == 200 and b"<html" in body.lower(), "dashboard index")
        st, _ = request(base, "GET", "/app.js")
        check(st == 200, "dashboard script")

        # Protocol robustness.
        resp = raw_exchange(port, b"GARBAGE\r\n\r\n")
        check(resp.startswith(b"HTTP/1.1 400"), "malformed request -> 400")
        resp = raw_exchange(port, b"PUT /x HTTP/1.1\r\nContent-Length: 999999\r\n\r\n")
        check(resp.startswith(b"HTTP/1.1 413"), "oversized body -> 413")
        resp = raw_exchange(port, b"GET /sovd/v1/apps HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n")
        check(resp.startswith(b"HTTP/1.1 501"), "chunked -> 501")

        # An idle connection must not block other clients (single-threaded server).
        idle = socket.create_connection(("127.0.0.1", port))
        idle.sendall(b"GET /sovd/v1/apps HTTP/1.1\r\n")
        t0 = time.time()
        st, _ = request(base, "GET", "/sovd/v1/apps")
        check(st == 200 and time.time() - t0 < 1.0, "server responsive with an idle client")

        # Concurrent clients.
        results = []

        def worker():
            for _ in range(20):
                results.append(request(base, "GET", "/sovd/v1/apps/adas/x-qnx-snapshot")[0])
        threads = [threading.Thread(target=worker) for _ in range(8)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check(results.count(200) == len(results) == 160, f"concurrent requests ({results.count(200)}/160)")
        idle.close()

        test_updates(base, ota_pack, root)
        check(proc.poll() is None, "gateway still running")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        shutil.rmtree(root, ignore_errors=True)
    check(proc.returncode == 0, f"clean shutdown (rc={proc.returncode})")
    print(f"gateway e2e: {'OK' if failures == 0 else f'{failures} failure(s)'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
