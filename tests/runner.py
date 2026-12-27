"""Runs proto/vectors/db-mysql.json against the server of this image with ember.so installed (tests/run.sh).

Starts the server with a fresh data directory, runs the vector file's `setup` as root while the agent socket is
missing (the server must keep answering, and count the drops), then binds the socket with `ember listen`, runs every
vector through tests/client.c and compares the submissions, then checks the server keeps answering once the socket
refuses and once it is gone again. The vector format is stated in the vector file's `description`.
"""

import base64
import hashlib
import hmac
import json
import os
import re
import select
import shutil
import subprocess
import sys
import time
import zlib

from conformance.operations import check_event
from evidence import Edge
from sensor import MARKER, standalone

SOCKET = "/run/ember/ember.sock"
SERVER_SOCKET = "/run/mysqld/mysqld.sock"
UUID4 = re.compile(r"^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$")

failures = []


def fail(msg):
    failures.append(msg)
    print("FAIL " + msg, flush=True)


def escape(s):
    return s.replace("\\", "\\\\").replace("\t", "\\t").replace("\n", "\\n")


class Client:
    """One tests/client.c process: one session at a time."""

    def __init__(self):
        self.p = subprocess.Popen(["ember-sql"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def call(self, *fields):
        self.p.stdin.write("\t".join(escape(str(f)) for f in fields) + "\n")
        self.p.stdin.flush()
        line = self.p.stdout.readline().rstrip("\n")
        if line.startswith("ok"):
            return 0, line[3:]
        _, no, msg = (line.split(" ", 2) + ["", ""])[:3]
        return int(no or -1), msg

    def connect(self, user, password="", database="", program="", tcp=True, multi=False):
        host, port, sock = ("127.0.0.1", 3306, "") if tcp else ("localhost", 0, SERVER_SOCKET)
        return self.call("connect", host, port, sock, user, password, database, program, int(multi))

    def close(self):
        self.p.stdin.close()
        self.p.wait()


def root_value(sql):
    c = Client()
    err, _ = c.connect("root", tcp=False)
    value = c.call("value", sql) if not err else (err, "")
    c.close()
    if value[0]:
        raise RuntimeError(f"{sql}: error {value[0]} {value[1]}")
    return value[1]


def status(name):
    return int(root_value(f"SHOW GLOBAL STATUS LIKE '{name}'"))


def initialize(settings):
    conf = next(d for d in ("/etc/mysql/conf.d", "/etc/my.cnf.d", "/etc/mysql/mariadb.conf.d")
                if os.path.exists(os.path.join(d, "ember.cnf")))
    with open(os.path.join(conf, "ember-test.cnf"), "w") as f:
        # `loose-`, as install.sh writes them: initializing the data directory runs without plugins
        f.write("[mysqld]\n" + "".join(f"loose-{k} = {v}\n" for k, v in settings.items()))
    log = open("/tmp/server.log", "w")
    init = ["mariadb-install-db", "--user=mysql", "--auth-root-authentication-method=normal", "--skip-test-db"]
    if subprocess.run(init, stdout=log, stderr=subprocess.STDOUT).returncode:
        print(open("/tmp/server.log").read())
        raise RuntimeError("initializing the data directory failed")
    os.makedirs("/run/mysqld", exist_ok=True)
    shutil.chown("/run/mysqld", "mysql", "mysql")

def start_server(local_only=False):
    log = open("/tmp/server.log", "a")
    options = ["--skip-networking"] if local_only else []
    server = subprocess.Popen(["mariadbd", "--user=mysql", "--bind-address=127.0.0.1", "--port=3306",
                               f"--socket={SERVER_SOCKET}", *options], stdout=log, stderr=subprocess.STDOUT)
    for _ in range(120):
        if server.poll() is not None:
            break
        c = Client()
        err, _ = c.connect("root", tcp=False)
        c.close()
        if not err:
            return server
        time.sleep(0.5)
    print(open("/tmp/server.log").read())
    raise RuntimeError("the server did not start")


class Listener:
    def __init__(self):
        os.makedirs(os.path.dirname(SOCKET), exist_ok=True)
        self.p = subprocess.Popen(["ember", "listen", SOCKET], stdout=subprocess.PIPE)
        self.buf = b""
        for _ in range(100):
            if os.path.exists(SOCKET):
                return
            time.sleep(0.05)
        raise RuntimeError("ember listen did not bind the socket")

    def read(self, count, timeout):
        """Up to `count` submissions, waiting at most `timeout` seconds for each."""
        out = []
        while len(out) < count:
            while b"\n" not in self.buf:
                ready, _, _ = select.select([self.p.stdout], [], [], timeout)
                if not ready:
                    return out
                chunk = os.read(self.p.stdout.fileno(), 1 << 20)
                if not chunk:
                    return out
                self.buf += chunk
            line, self.buf = self.buf.split(b"\n", 1)
            out.append(json.loads(line))
        return out

    def stop(self):
        self.p.kill()
        self.p.wait()


def camel(k):
    head, *rest = k.split("_")
    return head + "".join(w[:1].upper() + w[1:] for w in rest)


def norm(v):
    """Protojson with camelCase names and every number as a string, so equal messages compare equal."""
    if isinstance(v, dict):
        return {camel(k): norm(x) for k, x in v.items()}
    if isinstance(v, list):
        return [norm(x) for x in v]
    if isinstance(v, bool):
        return v
    if isinstance(v, int):
        return str(v)
    return v


def for_flavor(event, rules):
    """The expected event as MariaDB submits it (the vector file's `flavors`)."""
    event = json.loads(json.dumps(event))
    omit = set(rules.get("omit", []))
    queries = rules.get("queries", {})
    parts = []
    for part in event.get("parts", []):
        text = base64.b64decode(part["data"]).decode() if part["name"] == "query" else None
        if text in queries:
            data = queries[text].encode()
            part["data"] = base64.b64encode(data).decode()
            part["size"] = len(data)
        if "pairs" in part:
            pairs = [p for p in part["pairs"] if p["key"] not in omit]
            if not pairs:
                continue
            part["pairs"] = pairs
        parts.append(part)
    event["parts"] = parts
    if rules.get("principal") == "user" and "principal" in event:
        event["principal"] = event["principal"].rsplit("@", 1)[0]
    return event


def run_vector(v, rules, listener):
    c = Client()
    started = time.time() * 1000
    conn = v["connect"]
    err, connection = c.connect(conn["user"], conn.get("password", ""), conn.get("database", ""),
                                conn.get("program", ""), tcp=not conn.get("unix_socket", False),
                                multi=conn.get("multi_statements", False))
    if err != v.get("error", 0):
        fail(f"{v['name']}: connect answered {err} {connection}, expected {v.get('error', 0)}")
    connections = [connection] if not err else []
    for step in v.get("steps", []):
        if err:
            break
        if "sql" in step:
            got, msg = c.call("sql", step["sql"])
        elif "prepare" in step:
            got, msg = c.call("prepare", step["prepare"], *step.get("params", []))
        else:
            cu = step["change_user"]
            got, msg = c.call("change_user", cu["user"], cu.get("password", ""), cu.get("database", ""))
            if not got:
                connections.append(msg)
        if got != step.get("error", 0):
            fail(f"{v['name']}: {step} answered {got} {msg}")
    c.close()

    expected = [norm(for_flavor(e, rules)) for e in v["events"]]
    got = listener.read(len(expected), 5)
    got += listener.read(1, 0.3)  # nothing more may come
    if os.environ.get("EMBER_DUMP"):
        print(json.dumps({"vector": v["name"], "submissions": got}), flush=True)
    if len(got) != len(expected):
        fail(f"{v['name']}: {len(got)} submissions, expected {len(expected)}: {json.dumps(got)}")
        return len(got)
    now = time.time() * 1000
    for i, (sub, want) in enumerate(zip(got, expected)):
        event = sub.get("event")
        if event is None or set(sub) != {"event"}:
            fail(f"{v['name']} #{i}: not an event submission: {json.dumps(sub)}")
            continue
        # A statement sends no operation: its SQL names it.
        broken = check_event(event)
        if broken or event.get("source") == "db" and event.get("operation"):
            fail(f"{v['name']} #{i} breaks the operation standard: {broken or 'a statement with an operation'}")
        if not UUID4.match(event.pop("id", "")):
            fail(f"{v['name']} #{i}: id is not a UUIDv4")
        ts = int(event.pop("ts", 0))
        if not started - 1000 <= ts <= now + 1000:
            fail(f"{v['name']} #{i}: ts {ts} outside the run ({started:.0f}-{now:.0f})")
        server_id = event.pop("connection", {}).get("serverId", "0")
        if (connections and server_id not in connections) or server_id == "0":
            fail(f"{v['name']} #{i}: connection.serverId {server_id}, expected one of {connections or 'non-zero'}")
        if event != want:
            fail(f"{v['name']} #{i}:\n  got      {json.dumps(event, sort_keys=True)}\n"
                 f"  expected {json.dumps(want, sort_keys=True)}")
    return len(got)


# Run as root with the vectors' setup: routines run as their definer, root, whose statements are not the client's.
ROUTINES = [
    "CREATE TABLE shop.log (id INT)",
    "CREATE TRIGGER shop.logged AFTER INSERT ON shop.orders FOR EACH ROW INSERT INTO shop.log VALUES (NEW.id)",
    "CREATE FUNCTION shop.note(i INT) RETURNS INT BEGIN INSERT INTO log VALUES (i); RETURN i; END",
    "CREATE PROCEDURE shop.slow() BEGIN DO SLEEP(0.3); SELECT 1; END",
    "CREATE PROCEDURE shop.broken() BEGIN SELECT 1; SELECT * FROM missing; END",
    "CREATE PROCEDURE shop.dynamic() BEGIN PREPARE d FROM 'SELECT 5'; EXECUTE d; EXECUTE IMMEDIATE 'SELECT 6'; END",
]

# name, client commands, then the statement and error of each event; every one is the client's own (principal `shop`).
STATEMENTS = [
    ("a procedure, function or trigger is the client's statement, not those it runs",
     [("sql", "CALL slow()"), ("sql", "CALL broken()"), ("sql", "CALL dynamic()"), ("sql", "SELECT note(1)"),
      ("sql", "INSERT INTO orders VALUES (10, 1), (11, 1)"), ("sql", "BEGIN NOT ATOMIC SELECT 1; SELECT 2; END"),
      ("prepare", "CALL dynamic()"), ("prepare", "CALL broken()"), ("sql", "SELECT 1")],
     [("CALL slow()", 0), ("CALL broken()", 1146), ("CALL dynamic()", 0), ("SELECT note(1)", 0),
      ("INSERT INTO orders VALUES (10, 1), (11, 1)", 0), ("BEGIN NOT ATOMIC SELECT 1; SELECT 2; END", 0),
      ("CALL dynamic()", 0), ("CALL broken()", 1146), ("SELECT 1", 0)]),
    ("every statement of a query, around procedures and EXECUTE",
     [("sql", "PREPARE s FROM 'SELECT 2'"), ("sql", "SELECT 1; CALL slow(); SELECT 3"),
      ("sql", "SELECT 1; EXECUTE s; SELECT 3"), ("sql", "EXECUTE s; CALL dynamic()"), ("sql", "SELECT 1; SELEC 2")],
     [("PREPARE s FROM 'SELECT 2'", 0), ("SELECT 1", 0), ("CALL slow()", 0), ("SELECT 3", 0),
      ("SELECT 1", 0), ("SELECT 2", 0), ("SELECT 3", 0), ("SELECT 2", 0), ("CALL dynamic()", 0),
      ("SELECT 1", 0), ("SELEC 2", 1064)]),
    ("EXECUTE IMMEDIATE is one event",
     [("sql", "EXECUTE IMMEDIATE 'SELECT 7'"), ("sql", "EXECUTE IMMEDIATE 'CALL broken()'"),
      ("sql", "EXECUTE IMMEDIATE 'SELEC 7'"), ("sql", "EXECUTE IMMEDIATE 'CALL slow()'; SELECT 3")],
     [("SELECT 7", 0), ("CALL broken()", 1146), ("EXECUTE IMMEDIATE 'SELEC 7'", 1064), ("CALL slow()", 0),
      ("SELECT 3", 0)]),
    ("a statement that fails to prepare",
     [("prepare", "SELECT * FROM orders WHERE id = '1''"), ("prepare", "SELECT * FROM missing"),
      ("prepare", "SELECT 1")],
     [("SELECT * FROM orders WHERE id = '1''", 1064), ("SELECT * FROM missing", 1146), ("SELECT 1", 0)]),
    ("a bulk execution",
     [("bulk", "INSERT INTO orders VALUES (?, 1)", 20, 21, 22), ("bulk", "INSERT INTO orders VALUES (?, 1)", 23, 20)],
     [("INSERT INTO orders VALUES (?, 1)", 0), ("INSERT INTO orders VALUES (?, 1)", 1062)]),
]


def run_statements(name, commands, want, account, listener):
    user, password, database = account
    c = Client()
    c.connect(user, password, database, multi=True)
    ends = []
    for command in commands:
        c.call(*command)
        ends.append(time.time() * 1000)
    c.close()
    events = [s["event"] for s in listener.read(len(want) + 1, 5) + listener.read(1, 0.3)]
    got = []
    for event in events[1:]:
        parts = {p["name"]: p for p in event["parts"]}
        got.append((base64.b64decode(parts["query"]["data"]).decode(),
                    int(next(p["value"] for p in parts["result"]["pairs"] if p["key"] == "error"))))
        if event.get("principal") != user or event.get("clientAddress") != "127.0.0.1":
            fail(f"{name}: {got[-1]} of {event.get('principal')} at {event.get('clientAddress')}")
        if got[-1][0] == "CALL slow()" and len(got) == 1 and int(event["ts"]) > ends[0] - 290:
            fail(f"{name}: ts is not the start of the call, but of a statement in it")
    if got != want:
        fail(f"{name}:\n  got      {got}\n  expected {want}")
    return len(events)


def run_change_users(accounts, listener):
    """A failed change of user names the user it asked for, not the session's (nor its database)."""
    user, password, database = accounts[0]
    received = 0
    for asked, secret, into, error in (("root", "wrong", database, 1045), ("nobody", "wrong", database, 1045),
                                       (*accounts[1][:2], "mysql", 1044)):
        c = Client()
        c.connect(user, password, database)
        got, _ = c.call("change_user", asked, secret, into)
        c.close()
        events = [s["event"] for s in listener.read(2, 5) + listener.read(1, 0.3)]
        received += len(events)
        want = [{"key": "user", "value": asked}]
        event = events[-1]
        if got != error or len(events) != 2 or event.get("operation") != [{"key": "event", "value": "change_user"}] or "principal" in event or \
                event["parts"][0]["pairs"] != want or event["parts"][1]["pairs"] != [{"key": "error", "value": str(error)}]:
            fail(f"a failed change of user to {asked} answered {got}: {json.dumps(events)}")
    return received


def answers(user, password, database):
    c = Client()
    err, msg = c.connect(user, password, database)
    if not err:
        err, msg = c.call("sql", "SELECT 1")
    c.close()
    return err, msg


def platform_url(path, replace):
    """Rewrites the connection key file to name `replace` as its platform_url and returns the URL it named."""
    with open(path) as f:
        prefix, body = f.read().strip().split("_", 1)
    msg = base64.urlsafe_b64decode(body + "=" * (-len(body) % 4))[:-4]
    # platform_url is field 1, written first; ember-receiver's URL fits a one-byte length.
    if msg[0] != 0x0a or msg[1] >= 0x80:
        raise RuntimeError("unexpected connection key layout")
    old = msg[2:2 + msg[1]].decode()
    msg = bytes([0x0a, len(replace)]) + replace.encode() + msg[2 + msg[1]:]
    # Without O_CREAT, which protected_regular refuses even root on another user's file in /tmp.
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_TRUNC), "w") as f:
        f.write(prefix + "_" + base64.urlsafe_b64encode(msg + zlib.crc32(msg).to_bytes(4, "big")).decode().rstrip("="))
    return old


def run_standalone(smoke):
    with standalone("mysql", "127.0.0.1:3306", smoke) as (key, node, addresses):
        env = dict(os.environ, EMBER_KEY_FILE=key, EMBER_NODE=node, EMBER_ADDRESSES=addresses)
        if not smoke:
            subprocess.run(["/out/install.sh"], env=dict(env, EMBER_API_URL="ftp://127.0.0.1"), check=True)
            logged = os.path.getsize("/tmp/server.log")
            # start_server returns once the server answers.
            server = start_server(local_only=True)
            try:
                with open("/tmp/server.log") as f:
                    f.seek(logged)
                    if "ember: standalone sender unavailable" not in f.read():
                        raise RuntimeError("an invalid ember_api_url did not keep the standalone sender from starting")
            finally:
                server.terminate()
                if server.wait(timeout=20):
                    raise RuntimeError("standalone server shutdown failed")
            print("ok: an invalid ember_api_url keeps the sender from starting", flush=True)
            # Only ember_api_url reaches the receiver: the key now names a closed port.
            env["EMBER_API_URL"] = platform_url(key, "http://127.0.0.1:9")
        subprocess.run(["/out/install.sh"], env=env, check=True)
        server = start_server(local_only=True)
        try:
            if root_value("SELECT @@global.ember_node") != node:
                raise RuntimeError("standalone plugin settings not applied")
            c = Client()
            try:
                if c.connect("root", database="mysql", tcp=False)[0]:
                    raise RuntimeError("standalone connection failed")
                if c.call("value", f"SELECT '{MARKER}'") != (0, MARKER):
                    raise RuntimeError("standalone statement failed")
            finally:
                c.close()
            if status("Ember_sent") < 2:
                raise RuntimeError("standalone sender did not accept the submissions")
        finally:
            server.terminate()
            if server.wait(timeout=20):
                raise RuntimeError("standalone server shutdown failed")


# Synthetic. `S-` values must never leave the server, `K-` values must stay readable.
REDACT_SETUP = [
    "CREATE DATABASE redact",
    "CREATE TABLE redact.t (id INT, name TEXT, user_pass TEXT, api_token TEXT, value TEXT)",
]
CAPTURE_LIMIT = 400
CUT = "CREATE USER cut IDENTIFIED BY 'S-cut"
CUT = CUT.replace("CREATE USER", "CREATE /*" + "x" * (CAPTURE_LIMIT - len(CUT) - 5) + "*/ USER")
R = "'[redacted]'"

# statement, then what its evidence holds without rules (None: the statement as sent)
DEFAULTS = [
    ("INSERT INTO t (id, name, user_pass, value) VALUES (1, 'K-ann', 'S-pw1', 'K-blue'), (2, 'K-bob', 'S-pw2', 'K-red')",
     f"INSERT INTO t (id, name, user_pass, value) VALUES (1, 'K-ann', {R}, 'K-blue'), (2, 'K-bob', {R}, 'K-red')"),
    ("SELECT name FROM t WHERE id IN (SELECT id FROM t WHERE t.api_token = 'S-token' AND value = 'K-blue')",
     f"SELECT name FROM t WHERE id IN (SELECT id FROM t WHERE t.api_token = {R} AND value = 'K-blue')"),
    ("UPDATE t SET `user_pass` = 'S-it''s', value = 'K-green' WHERE id = 1",
     f"UPDATE t SET `user_pass` = {R}, value = 'K-green' WHERE id = 1"),
    ("CREATE USER redacted IDENTIFIED BY 'S-login'", f"CREATE USER redacted IDENTIFIED BY {R}"),
    ("SET PASSWORD FOR redacted = PASSWORD('S-set')", f"SET PASSWORD FOR redacted = PASSWORD({R})"),
    ("SELECT id FROM t WHERE user_pass = MD5('S-md5') AND name = LOWER('K-lower')",
     f"SELECT id FROM t WHERE user_pass = MD5({R}) AND name = LOWER('K-lower')"),
    ("""UPDATE t SET value = '{"db":{"password":"S-json"},"value":"K-json"}'""",
     """UPDATE t SET value = '{"db":{"password":"[redacted]"},"value":"K-json"}'"""),
    ("UPDATE t SET value = 'mysql://K-user:S-url@db/shop?token=S-query&page=K-page'",
     "UPDATE t SET value = 'mysql://K-user:[redacted]@db/shop?token=[redacted]&page=K-page'"),
    ("SELECT user_pass, 'K-tokens' FROM t LIMIT 10", None),
    (CUT + "off'", CUT[:-len("'S-cut")] + R),
]

# A runtime that ships the operation standard names a statement's `command`; older ones, up to v0.7.0, its `verb`.
COMMAND = "command" if os.path.exists("/runtime/proto/vectors/operations.json") else "verb"
# A statement and the operation the platform receives for it.
OPERATIONS = [
    ("SELECT name FROM t WHERE id = 7", {COMMAND: "SELECT", "table": "t"}),
    ("insert into redact.t (id) values (8)", {COMMAND: "INSERT", "table": "t"}),
    ("UPDATE LOW_PRIORITY t SET value = 'K-blue' WHERE id = 7", {COMMAND: "UPDATE", "table": "t"}),
    ("SELECT 1", {COMMAND: "SELECT"}),
    ("BEGIN", {COMMAND: "BEGIN"}),
]

RULES = "query.value, query.$* !query.user_pass session.user"
RULED = [
    ("INSERT INTO t (name, value) VALUES ('K-ann', 'S-value')", f"INSERT INTO t (name, value) VALUES ('K-ann', {R})"),
    ("SELECT id FROM t WHERE api_token = 'S-token' AND user_pass = 'K-kept' AND name = 'K-ann'",
     f"SELECT id FROM t WHERE api_token = {R} AND user_pass = 'K-kept' AND name = 'K-ann'"),
    ("SELECT AES_ENCRYPT(name, 'S-aes') FROM t", f"SELECT AES_ENCRYPT(name, {R}) FROM t"),
    ("INSERT INTO t VALUES (3, 'S-position', NULL, NULL, NULL)",
     f"INSERT INTO t VALUES ({R}, {R}, NULL, NULL, NULL)"),
]
IDENTITY_KEY = "synthetic-identity-key-0123456789abcdef"


def identity(domain, value):
    return hmac.new(IDENTITY_KEY.encode(), f"{domain}:{value}".encode(), hashlib.sha256).hexdigest()


def run_redaction_case(edge, statements, settings, reinstall=False):
    """Runs `statements` with the sender reporting to `edge`; returns what the server logged and counted."""
    paths = {"EMBER_KEY_FILE": ("/tmp/redact.key", edge.connection_key()),
             "EMBER_IDENTITY_KEY_FILE": ("/tmp/identity.key", settings.get("EMBER_IDENTITY_KEY_FILE"))}
    env = dict(os.environ, EMBER_NODE="shop-db", EMBER_ADDRESSES="127.0.0.1:3306", **settings)
    for name, (path, content) in paths.items():
        if content is not None:
            if os.path.exists(path):  # protected_regular refuses even root a write to another user's file in /tmp
                os.remove(path)
            with open(path, "w") as f:
                f.write(content)
            shutil.chown(path, "mysql", "mysql")
            os.chmod(path, 0o600)
            env[name] = path
    subprocess.run(["/out/install.sh"], env=env, check=True)
    logged = os.path.getsize("/tmp/server.log")
    server = start_server()
    try:
        if reinstall:
            c = Client()
            c.connect("root", tcp=False)
            for sql in ("UNINSTALL SONAME 'ember'", "INSTALL SONAME 'ember'"):
                err, msg = c.call("sql", sql)
                if err:
                    raise RuntimeError(f"{sql}: {err} {msg}")
            c.close()
        c = Client()
        err, msg = c.connect("root", database="redact")
        if err:
            raise RuntimeError(f"connect: {err} {msg}")
        for sql in statements:
            err, msg = c.call("sql", sql)
            if err and not sql.startswith("CREATE /*"):
                raise RuntimeError(f"{sql}: {err} {msg}")
        c.close()
        dropped = status("Ember_dropped")
    finally:
        # Right away: what is still queued must be sent when the server exits.
        server.terminate()
        if server.wait(timeout=20):
            raise RuntimeError("server shutdown failed")
    with open("/tmp/server.log") as f:
        f.seek(logged)
        return f.read(), dropped


def run_redaction():
    """What the sealed evidence holds, opened, by default, with rules and an identity key, and with invalid ones."""
    server = start_server()
    c = Client()
    c.connect("root", tcp=False)
    for sql in REDACT_SETUP:
        err, msg = c.call("sql", sql)
        if err:
            raise RuntimeError(f"{sql}: {err} {msg}")
    c.close()
    server.terminate()
    server.wait(timeout=20)
    with open("/etc/mysql/conf.d/ember-test.cnf", "a") as f:
        f.write(f"loose-ember_capture_limit = {CAPTURE_LIMIT}\n")

    for name, cases, settings in (("defaults", DEFAULTS, {}),
                                  ("rules", RULED, {"EMBER_REDACT": RULES, "EMBER_IDENTITY_KEY_FILE": IDENTITY_KEY})):
        edge = Edge()
        log, _ = run_redaction_case(edge, [sql for sql, _ in cases], settings, reinstall=name == "rules")
        want = [sealed or sql for sql, sealed in cases]
        edge.until(lambda: all(w in edge.statements() for w in want), f"{name}: the expected evidence {want}")
        edge.close()
        opened = json.dumps(edge.events)
        if "S-" in opened:
            fail(f"{name}: a secret is in the evidence: {opened}")
        literals = re.findall(r"[SK]-\w+", " ".join(sql for sql, _ in cases))
        if any(s.encode() in b"".join(edge.wire) for s in literals):
            fail(f"{name}: a literal left the server unsealed")
        if "S-" in log or IDENTITY_KEY in log:
            fail(f"{name}: a secret is in the server's log")
        login = next(e for e in edge.events if e["source"] == "db_session" and e["client"])
        expected = ("[redacted]", identity("user", "root"), identity("address", "127.0.0.1")) if settings else \
            ("root", "root", "127.0.0.1")
        if (login["parts"]["session"]["user"], login["principal"], login["client"]) != expected:
            fail(f"{name}: the login is {login}, expected {expected}")
        if login["parts"]["session"]["database"] != "redact" or login["parts"]["result"] != {"error": "0"}:
            fail(f"{name}: the login lost its database or result: {login}")

    edge = Edge()
    run_redaction_case(edge, [sql for sql, _ in OPERATIONS], {})
    got = lambda: [e["operation"] for e in edge.events if e["client"]]
    want = [{"event": "connect"}] + [operation for _, operation in OPERATIONS]
    edge.until(lambda: len(got()) >= len(want), f"operations {want}")
    edge.close()
    if got() != want:
        fail(f"the platform received the operations {got()}, expected {want}")

    for settings, reason in (({"EMBER_REDACT": "query.value !"}, "standalone sender unavailable"),
                             ({"EMBER_IDENTITY_KEY_FILE": "S-short"}, "cannot start the sender")):
        edge = Edge()
        log, dropped = run_redaction_case(edge, ["SELECT 'S-invalid'"], settings)
        edge.close()
        if reason not in log or "S-" in log or not dropped or edge.requests:
            fail(f"invalid {settings}: {dropped} dropped, requests {edge.requests}, log {log}")

    for settings in ({"EMBER_REDACT": "query.value"}, {"EMBER_IDENTITY_KEY": IDENTITY_KEY}):
        if not subprocess.run(["/out/install.sh"], env=dict(os.environ, **settings), stderr=subprocess.DEVNULL).returncode:
            fail(f"install.sh accepted {list(settings)} without a standalone sender or as a value")
    if failures:
        print(f"{len(failures)} failures")
        sys.exit(1)
    print("ok: sealed evidence without secrets, by default, by rule and with an identity key; invalid settings send nothing")


def main():
    if sys.argv[1] == "--smoke":
        initialize({})
        return run_standalone(True)
    doc = json.load(open(sys.argv[1]))
    rules = doc["flavors"]["mariadb"]
    initialize(doc["settings"])
    server = start_server()
    try:
        # the agent socket is missing: setup runs, its submissions are dropped
        c = Client()
        c.connect("root", tcp=False)
        for sql in doc["setup"] + ROUTINES:
            err, msg = c.call("sql", sql)
            if err:
                raise RuntimeError(f"setup {sql}: {err} {msg}")
        c.close()
        if status("Ember_dropped") < len(doc["setup"]) or status("Ember_sent") != 0:
            fail("the setup's submissions to a missing socket were not counted as dropped")

        listener = Listener()
        received = 0
        for v in doc["vectors"]:
            received += run_vector(v, rules, listener)
        for name, commands, want in STATEMENTS:
            received += run_statements(name, commands, want, doc["accounts"][0], listener)
        received += run_change_users(doc["accounts"], listener)
        listener.stop()
        if status("Ember_sent") != received:
            fail(f"Ember_sent {status('Ember_sent')}, but ember listen received {received}")

        user, password, database = doc["accounts"][0]
        for state in ("refusing", "missing"):
            if state == "missing":
                os.remove(SOCKET)
            # reading the counter drops submissions of its own: count those, then the session's on top
            base = status("Ember_dropped")
            own = status("Ember_dropped") - base
            err, msg = answers(user, password, database)
            if err:
                fail(f"with the agent socket {state} the server answered {err} {msg}")
            if status("Ember_dropped") - base - own <= own:
                fail(f"with the agent socket {state} the session's drops were not counted")
    finally:
        server.terminate()
        server.wait()
    if failures:
        print(open("/tmp/server.log").read()[-4000:])
        print(f"{len(failures)} failures ({len(doc['vectors'])} vectors)")
        sys.exit(1)
    print(f"ok: {len(doc['vectors'])} vectors, {len(STATEMENTS)} statement cases, changes of user and the failure modes")
    run_standalone(False)
    run_redaction()


if __name__ == "__main__":
    main()
