import http.client, json, sys, threading

H = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
P = int(sys.argv[2]) if len(sys.argv) > 2 else 8080
C = int(sys.argv[3]) if len(sys.argv) > 3 else 100
N = int(sys.argv[4]) if len(sys.argv) > 4 else 100
bad = []


def call(c, m, p, b=None):
    body = json.dumps(b) if b is not None else None
    c.request(m, p, body, {"Content-Type": "application/json"})
    r = c.getresponse()
    d = r.read()
    return r.status, (json.loads(d) if d else None)


def work(i):
    try:
        c = http.client.HTTPConnection(H, P, timeout=60)
        for _ in range(N):
            s, _b = call(c, "POST", f"/items/{i}/increment", {"delta": 1})
            if s != 200:
                bad.append(s)
    except Exception as e:
        bad.append(repr(e))


c = http.client.HTTPConnection(H, P, timeout=60)
s, item = call(c, "POST", "/items", {"name": "race", "value": 0})
assert s == 201
iid = item["id"]
ts = [threading.Thread(target=work, args=(iid,)) for _ in range(C)]
for t in ts:
    t.start()
for t in ts:
    t.join()
s, item = call(c, "GET", f"/items/{iid}")
ok = item["value"] == C * N and not bad
print("expected", C * N, "actual", item["value"], "errors", len(bad))
print("PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)