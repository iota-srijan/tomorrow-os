"""Runs INSIDE a mounted timefs (see run.sh) and tries to find a difference
between it and the normal Linux file system.

1. The same random operations on both, then compare every file.
2. Programs that are picky about file systems: gcc, SQLite, git if installed.
3. Time travel: copy the state now and then, later compare it with /.time.
"""
import os, random, shutil, sqlite3, subprocess, sys, tempfile, time

HERE = os.getcwd()
REF = tempfile.mkdtemp(prefix="reference-")
seed = int(sys.argv[1]) if len(sys.argv) > 1 else 1
random.seed(seed)


def tree(root):
    """path -> (kind, permissions, links, content) for everything below root"""
    out = {}
    for base, dirs, files in os.walk(root):
        for name in dirs + files:
            p = os.path.join(base, name)
            st = os.lstat(p)
            rel = os.path.relpath(p, root)
            if os.path.islink(p):
                out[rel] = ("link", os.readlink(p))
            elif os.path.isdir(p):
                out[rel] = ("dir", st.st_mode, st.st_nlink)
            else:
                with open(p, "rb") as f:
                    out[rel] = ("file", st.st_mode, st.st_nlink, st.st_size, f.read())
    return out


def both(action):
    """do it in both worlds, and expect the same result or the same error"""
    results = []
    for root in (HERE, REF):
        try:
            results.append(("ok", action(root)))
        except OSError as e:
            results.append(("error", e.errno))
    assert results[0] == results[1], f"timefs says {results[0]}, Linux says {results[1]}"


def random_path():
    return "/".join(random.choice("abcd") for _ in range(random.randint(1, 3)))


def random_step():
    a, b = random_path(), random_path()
    kind = random.randrange(11)
    if kind <= 2:
        data, off = random.randbytes(random.randint(0, 9000)), random.randint(0, 70000)

        def write(r):
            fd = os.open(f"{r}/{a}", os.O_RDWR | os.O_CREAT, 0o644)
            os.pwrite(fd, data, off)
            os.close(fd)
        both(write)
    elif kind == 3: both(lambda r: os.mkdir(f"{r}/{a}"))
    elif kind == 4: both(lambda r: os.unlink(f"{r}/{a}"))
    elif kind == 5: both(lambda r: os.rmdir(f"{r}/{a}"))
    elif kind == 6: both(lambda r: os.rename(f"{r}/{a}", f"{r}/{b}"))
    elif kind == 7: both(lambda r: os.link(f"{r}/{a}", f"{r}/{b}"))
    elif kind == 8: n = random.randint(0, 60000); both(lambda r: os.truncate(f"{r}/{a}", n))
    elif kind == 9: both(lambda r: os.symlink(b, f"{r}/{a}"))
    elif kind == 10: m = random.choice([0o600, 0o644, 0o755]); both(lambda r: os.chmod(f"{r}/{a}", m) if not os.path.isdir(f"{r}/{a}") else None)


def newest_version():
    return max(int(n) for n in os.listdir(f"{HERE}/.time"))


def sync():
    fd = os.open(HERE, os.O_RDONLY)
    os.fsync(fd)
    os.close(fd)


# 1 and 3 together
past = []
for step in range(3000):
    random_step()
    if step % 500 == 499:
        assert tree(HERE) == tree(REF), f"different after step {step}"
        sync()
        copy = tempfile.mkdtemp(prefix="past-")
        shutil.copytree(REF, copy, symlinks=True, dirs_exist_ok=True)
        past.append((newest_version(), copy))
print(f"3000 random operations: identical to the Linux file system ({len(tree(HERE))} files and directories)")

for version, copy in past:
    then, expected = tree(f"{HERE}/.time/{version}"), tree(copy)
    # Old versions are shown without write permission, and copytree turned hard
    # links into separate files. Names, sizes, contents and the rest must match.
    strip = lambda t: {k: (v[1] & ~0o222, v[3], v[4]) if v[0] == "file" else (v[0],) if v[0] == "dir" else v for k, v in t.items()}
    assert strip(then) == strip(expected), f"version {version} is not what it was"
    shutil.rmtree(copy)
print(f"{len(past)} old versions read back through .time: exactly as they were")

try:
    open(f"{HERE}/.time/{past[0][0]}/new", "w")
    raise AssertionError("the past could be changed")
except OSError as e:
    print(f"writing into the past: refused ({e.strerror})")

# a deleted file that is still open must stay usable
f = open(f"{HERE}/ghost", "w+b")
f.write(b"boo" * 5000); f.flush()
os.unlink(f"{HERE}/ghost")
f.seek(0); assert f.read() == b"boo" * 5000
f.close()
print("deleted but still open file: still readable")

# 2. real programs
with open("hello.c", "w") as f:
    f.write('#include <stdio.h>\nint main(void) { puts("compiled and run on timefs"); }\n')
subprocess.run(["gcc", "hello.c", "-o", "hello"], check=True)
print("gcc:", subprocess.run(["./hello"], check=True, capture_output=True, text=True).stdout.strip())

db = sqlite3.connect("shop.db")
db.execute("create table t(id integer primary key, v text)")
for i in range(30):
    with db:
        db.executemany("insert into t(v) values (?)", [(f"row {i} {j}",) for j in range(200)])
assert db.execute("select count(*) from t").fetchone()[0] == 6000
assert db.execute("pragma integrity_check").fetchone()[0] == "ok"
db.close()
print("SQLite: 30 transactions, 6000 rows, integrity ok")

if shutil.which("git"):
    env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@t", GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@t")
    for c in ("init -q repo", "-C repo commit -q --allow-empty -m one", "-C repo fsck --strict"):
        subprocess.run(["git"] + c.split(), check=True, env=env, capture_output=True)
    print("git: init, commit, fsck ok")

shutil.rmtree(REF)
