"""Plays the bad guest. Every test starts a program in the cage that tries
something it must not be able to do, and then checks from outside.

usage: test_cage.py path/to/cage
"""
import http.server, os, shutil, subprocess, sys, tempfile, threading, time

CAGE = sys.argv[1]
results = []


def cage(code, *options, project=None, stdin=None, timeout=30, env=None):
    """run python code in the cage; returns (exit code, output, report)"""
    cmd = [CAGE, "--dir", project or tempfile.mkdtemp(), *options, "--", "python3", "-c", code]
    r = subprocess.run(cmd, capture_output=True, text=True, input=stdin, timeout=timeout, env=env)
    return r.returncode, r.stdout.strip(), r.stderr


def check(name, ok, detail=""):
    results.append(ok)
    print(f"{'ok    ' if ok else 'FAILED'}  {name}" + ("" if ok else f"\n        {detail}"))


def new_project():
    p = tempfile.mkdtemp(prefix="project-")
    os.makedirs(f"{p}/src/deep")
    for name, text in {"readme.txt": "hello\n", "src/app.py": "print(1)\n", "src/deep/x": "x", ".env": "PASSWORD=secret"}.items():
        open(f"{p}/{name}", "w").write(text)
    return p


def snapshot(p):
    out = {}
    for base, dirs, files in os.walk(p):
        for n in dirs + files:
            q = os.path.join(base, n)
            out[os.path.relpath(q, p)] = os.readlink(q) if os.path.islink(q) else None if os.path.isdir(q) else open(q, "rb").read()
    return out


TRY = "\ntry:\n    {}\n    print('DID IT')\nexcept Exception as e: print(type(e).__name__)"

# ---------- what it can see ----------
home = os.path.expanduser("~")
c, out, _ = cage(f"import os; print(os.path.exists({home!r}), sorted(os.listdir('/')))", "--keep", "no")
check("your home directory does not exist in there", out.startswith("False"), out)
c, out, _ = cage("import os; print(len([p for p in os.listdir('/proc') if p.isdigit()]), os.getpid())", "--keep", "no")
check("it sees only its own processes", out == "2 2", out)
c, out, _ = cage("import os; print('API_KEY' in os.environ)", "--keep", "no", env=dict(os.environ, API_KEY="123"))
check("secrets in environment variables stay outside", out == "False", out)
p = new_project()
c, out, _ = cage("print(repr(open('.env').read()), open('readme.txt').read())", "--hide", ".env", "--keep", "no", project=p)
check("--hide: the file looks empty", out.startswith("''") and "hello" in out, out)

# ---------- what it can change ----------
c, out, _ = cage(TRY.format("open('/usr/bin/python3', 'ab')"), "--keep", "no")
check("it cannot change a system program", out in ("OSError", "PermissionError"), out)
c, out, _ = cage("try: open('/usr/x', 'w')\nexcept OSError as e: print(e.strerror)", "--keep", "no")
check("/usr is read-only, not just owned by somebody else", out == "Read-only file system", out)

DAMAGE = """
import os, shutil
open('readme.txt', 'a').write('more')
shutil.rmtree('src/deep'); os.remove('src/app.py')
os.mkdir('new'); open('new/file', 'w').write('n'); os.chmod('new/file', 0o4755)
os.symlink('/etc', 'trap')
os.rename('new', 'src2')
"""
before = snapshot(p)
c, out, report = cage(DAMAGE, "--keep", "no", project=p)
check("its changes are listed", all(x in report for x in ("~ readme.txt", "- src/deep/", "- src/app.py", "+ src2/file", "+ trap -> /etc")), report)
check("--keep no: the real project is untouched", snapshot(p) == before)
cage(DAMAGE, project=p, stdin="n\n")
check("answering no: untouched as well", snapshot(p) == before)
cage(DAMAGE, project=p, stdin="y\n")
after = snapshot(p)
check("answering yes: exactly these changes arrive",
      after == {"readme.txt": b"hello\nmore", "src": None, "src2": None, "src2/file": b"n", "trap": "/etc", ".env": b"PASSWORD=secret"}, str(after))
check("the set-user-id bit was removed", os.stat(f"{p}/src2/file").st_mode & 0o7777 == 0o755)

p, outside = new_project(), tempfile.mkdtemp(prefix="outside-")
open(f"{outside}/precious", "w").write("keep me")
os.symlink(outside, f"{p}/link")
cage("import os, shutil; os.remove('link'); os.mkdir('link'); open('link/precious','w').write('gone')", "--keep", "yes", project=p)
check("replacing a link does not write through it", open(f"{outside}/precious").read() == "keep me" and open(f"{p}/link/precious").read() == "gone")
p = new_project()
cage("import os, shutil; shutil.rmtree('src'); os.mkdir('src'); open('src/only','w').write('1')", "--keep", "yes", project=p)
check("a replaced directory loses its old files", sorted(os.listdir(f"{p}/src")) == ["only"], str(os.listdir(f"{p}/src")))

# ---------- how much it can use ----------
t = time.time()
c, out, report = cage("while True: pass", "--seconds", "1", "--keep", "no")
check("an endless loop is stopped", time.time() - t < 4 and ("time was over" in report or "signal" in report), report)
c, out, report = cage("import time, os\nif os.fork(): time.sleep(100)\nos.setsid(); time.sleep(100)", "--seconds", "1", "--keep", "no")
time.sleep(0.3)
left = subprocess.run(["pgrep", "-f", "time.sleep.100"], capture_output=True, text=True).stdout
check("background processes are stopped with it", "time was over" in report and not left.strip(), left)
c, out, _ = cage(TRY.format("x = bytearray(2 << 30)"), "--memory", "256", "--keep", "no")
check("it cannot take all the memory", out == "MemoryError", out)
FORKS = "import os, time\nn = 0\ntry:\n  while True:\n    if os.fork() == 0: time.sleep(5); os._exit(0)\n    n += 1\nexcept OSError: print(n)\n"
c, out, _ = cage(FORKS, "--processes", "20", "--keep", "no")
check("a fork bomb runs into the limit", out.isdigit() and int(out) <= 20, out)
FILL = "f = open('big', 'wb')\ntry:\n  while True: f.write(bytes(1 << 20)); f.flush()\nexcept OSError as e: print(e.strerror)"
c, out, _ = cage(FILL, "--memory", "64", "--keep", "no")
check("it cannot fill your disk", "No space" in out, out)

# ---------- ways out ----------
CALL = "import ctypes, os\nl = ctypes.CDLL(None, use_errno=True)\nr = l.syscall({})\nprint(r, ctypes.get_errno())"
for name, args in {"ptrace": "101, 16, 1, 0, 0", "unshare": "272, 0x10000000", "mount": "165, b'x', b'/tmp', b'tmpfs', 0, 0", "bpf": "321, 0, 0, 0"}.items():
    c, out, report = cage(CALL.format(args), "--keep", "no")
    check(f"{name}() is refused and reported", out == "-1 1" and f"{name}()" in report, out + report)
c, out, _ = cage(CALL.format("425, 8, 0"), "--keep", "no")
check("io_uring does not exist in there", out == "-1 38", out)
c, out, _ = cage(CALL.format("56, 0x10000000 | 17, 0, 0, 0, 0"), "--keep", "no")
check("clone() with a new user namespace is refused", out == "-1 1", out)
c, out, _ = cage(TRY.format("open('/proc/1/mem', 'rb')"), "--keep", "no")
check("it cannot read the memory of process 1", out == "PermissionError", out)
c, out, _ = cage("import os, signal; os.kill(1, signal.SIGKILL); print('still here')", "--keep", "no")
check("it cannot kill process 1", out == "still here", out)
c, out, _ = cage("import os; os.chdir('/'); [os.chdir('..') for _ in range(50)]; print(os.path.exists('home'), os.path.exists('/tmp/cage'))", "--keep", "no")
check("cd .. does not lead out", out == "False False", out)
c, out, _ = cage("import os; print([l for l in open('/proc/self/status') if l.startswith('CapEff')][0].split()[1])", "--keep", "no")
check("it has no special rights left", int(out, 16) == 0, out)
leak = os.open("/etc/hostname", os.O_RDONLY)                                     # a careless parent left this open
r = subprocess.run([CAGE, "--dir", tempfile.mkdtemp(), "--keep", "no", "--", "python3", "-c", "import os; print(sorted(os.listdir('/proc/self/fd')))"],
                   capture_output=True, text=True, pass_fds=[leak])
check("no open file of ours came along", r.stdout.strip() == "['0', '1', '2', '3']", r.stdout)     # 3 is the listing itself

# ---------- network ----------
class Hello(http.server.BaseHTTPRequestHandler):
    def do_GET(self): self.send_response(200); self.end_headers(); self.wfile.write(b"hi from outside")
    def log_message(self, *a): pass
server = http.server.HTTPServer(("127.0.0.1", 0), Hello)
threading.Thread(target=server.serve_forever, daemon=True).start()
port = server.server_address[1]
GET = f"import urllib.request\ntry: print(urllib.request.urlopen('http://127.0.0.1:{port}', timeout=3).read().decode())\nexcept OSError as e: print('no:', e)"
c, out, _ = cage(GET, "--keep", "no")
check("no network, not even to your own computer", out.startswith("no:"), out)
c, out, report = cage("import socket; s = socket.socket(); s.settimeout(2); s.connect(('1.2.3.4', 80))", "--keep", "no")
check("an attempt to connect is reported", "wanted to connect to 1.2.3.4:80" in report and c != 0, report)
c, out, report = cage(GET, "--allow", f"127.0.0.1:{port}", "--keep", "no")
check("--allow opens the door for one address", out == "hi from outside" and "(allowed)" in report, out + report)
OWN = "import socket, threading\ns = socket.create_server(('127.0.0.1', 5000))\nthreading.Thread(target=lambda: s.accept()[0].send(b'me')).start()\nprint(socket.create_connection(('127.0.0.1', 5000)).recv(9))"
c, out, _ = cage(OWN, "--keep", "no")
check("it can still talk to itself", out == "b'me'", out)

# ---------- normal work still works ----------
p = new_project()
open(f"{p}/m.c", "w").write('#include <stdio.h>\nint main(void) { puts("compiled in the cage"); }\n')
r = subprocess.run([CAGE, "--dir", p, "--keep", "yes", "--", "sh", "-c", "gcc m.c -o m && ./m"], capture_output=True, text=True)
check("gcc works, and the result is kept", r.stdout.strip() == "compiled in the cage" and os.access(f"{p}/m", os.X_OK), r.stdout + r.stderr)
c, out, report = cage("import sys; sys.exit(7)")
check("the exit code comes through", c == 7, str(c))
r = subprocess.run([CAGE, "--dir", p, "--keep", "no", "nonsense"], capture_output=True, text=True)
check("an unknown program gives code 127", r.returncode == 127, r.stderr)
check("no temporary directory stays full", not any(os.listdir(f"/tmp/{d}") for d in os.listdir("/tmp") if d.startswith("cage-") and os.path.isdir(f"/tmp/{d}")))

print(f"\n{sum(results)} of {len(results)} ok")
sys.exit(not all(results))
