#!/usr/bin/env python3
"""Deploy a title folder to the console, launch it, follow its klog lines, pull files back.

  run-title.py build/ps5/titles/PPSA99201 --tag capdump --pull capdump.json [--timeout 120]

Steps: close the title if running; upload the folder to /data/homebrew/<ID> over FTP (each file
under a temporary name, then renamed; eboot.bin and param.json last); launch through the control
payload; print klog lines containing "[<tag>" until "[<tag>] done", a crash, or the timeout; pull
the named files from the title folder into logs/<ID>/. Needs tools/ps5/up.sh to have run.
With MKW_KSTUFF_PAUSE=1 (D-112): kstuff is resumed before every launch and kill (a paused kstuff refuses
fake-signed launches) and paused through kstuffctl once the title logs --kstuff-ready ("boot: guest starts").
"""
import argparse, os, signal, subprocess, sys, time

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


def load_env():
    env = {}
    for line in open(os.path.join(ROOT, "config", "local.env")):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            env[k] = v.strip('"')
    return env


ENV = load_env()
HOST = ENV["PS5_HOST"]
FTP_PORT = int(ENV.get("PS5_FTP_PORT", 2121))
CTL_PORT = int(ENV.get("PS5_CTL_PORT", 9111))
KSTUFF_PORT = int(ENV.get("PS5_KSTUFF_PORT", 9112))
# MKW_KSTUFF_PAUSE=1 (environment or config/local.env; D-112): kstuff paused through the kstuffctl payload once the
# title is up, resumed before every launch and kill and on every way out of this script.
KSTUFF_PAUSE = os.environ.get("MKW_KSTUFF_PAUSE", ENV.get("MKW_KSTUFF_PAUSE", "0")) == "1"
KLOG = os.path.join(ROOT, "logs", "klog.txt")


# Network access goes through nc and curl: on this Mac the Homebrew Python is refused local-network
# connections ("No route to host") while system binaries are allowed.
def ctl(cmd, timeout=90):
    p = subprocess.run(["nc", "-w", str(timeout), HOST, str(CTL_PORT)], input=cmd + "\n",
                       capture_output=True, text=True)
    return p.stdout.strip()


def kstuff(cmd, timeout=10):
    p = subprocess.run(["nc", "-w", str(timeout), HOST, str(KSTUFF_PORT)], input=cmd + "\n",
                       capture_output=True, text=True)
    return p.stdout.strip() or f"(kstuffctl did not answer on {KSTUFF_PORT})"


def kstuff_up():
    return subprocess.run(["nc", "-z", "-G", "3", HOST, str(KSTUFF_PORT)], capture_output=True).returncode == 0


def kstuff_resume(why):
    if KSTUFF_PAUSE:
        print(kstuff(f"kstuff resume run-title.py: {why}"))


FTP = f"ftp://{HOST}:{FTP_PORT}"


def curl(*args):
    return subprocess.run(["curl", "-s", "-S", "--max-time", "600", *args], capture_output=True, text=True)


def upload(local, remote):
    files = []
    for d, _, names in os.walk(local):
        rel = os.path.relpath(d, local)
        rdir = remote if rel == "." else remote + "/" + rel.replace(os.sep, "/")
        for n in names:
            if n != ".DS_Store":
                files.append((os.path.join(d, n), rdir + "/" + n))
    # eboot.bin and param.json last, so a half-finished upload is never launchable.
    files.sort(key=lambda p: (p[1].endswith("/eboot.bin"), p[1].endswith("/param.json")))
    total = 0
    for src, dst in files:
        tmp = dst + ".upload"
        r = curl("--ftp-create-dirs", "-T", src, FTP + tmp)
        if r.returncode:
            sys.exit(f"upload of {src} failed: {r.stderr.strip()}")
        curl("-Q", f"-DELE {dst}", FTP + "/")  # may fail if absent; fine
        r = curl("-Q", f"-RNFR {tmp}", "-Q", f"-RNTO {dst}", FTP + "/")
        if r.returncode:
            sys.exit(f"rename to {dst} failed: {r.stderr.strip()}")
        total += os.path.getsize(src)
    print(f"uploaded {len(files)} files, {total / 1e6:.1f} MB to {remote}")


def pull(remote_dir, names, local_dir):
    os.makedirs(local_dir, exist_ok=True)
    for n in names:
        dst = os.path.join(local_dir, n)
        r = curl("-o", dst, f"{FTP}{remote_dir}/{n}")
        if r.returncode:
            print(f"could not pull {n}: {r.stderr.strip()}")
        else:
            print(f"pulled {n} -> {os.path.relpath(dst, ROOT)} ({os.path.getsize(dst)} bytes)")


def ensure_klog():
    if not os.path.exists(KLOG) or time.time() - os.path.getmtime(KLOG) > 60:
        subprocess.run([os.path.join(ROOT, "tools", "ps5", "klog.sh"), "start"], check=False)
        time.sleep(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder")
    ap.add_argument("--tag", required=True)
    ap.add_argument("--pull", nargs="*", default=[])
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--no-upload", action="store_true")
    ap.add_argument("--kstuff-ready", default="boot: guest starts",
                    help="with MKW_KSTUFF_PAUSE=1: the title line after which kstuff is paused")
    a = ap.parse_args()
    title = os.path.basename(a.folder.rstrip("/"))
    remote = f"/data/homebrew/{title}"
    # The control service dies with the console's rest mode or a restart; without it nothing can be
    # launched, so stop here instead of waiting for output that will never come.
    if subprocess.run(["nc", "-z", "-G", "3", HOST, str(CTL_PORT)], capture_output=True).returncode:
        sys.exit(f"control service not listening on {HOST}:{CTL_PORT}: run tools/ps5/up.sh first")
    global KSTUFF_PAUSE
    if KSTUFF_PAUSE and not kstuff_up():
        print(f"MKW_KSTUFF_PAUSE=1 but kstuffctl is not listening on {KSTUFF_PORT} (MKW_KSTUFF_PAUSE=1 tools/ps5/up.sh "
              "loads it): kstuff stays active for this run")
        KSTUFF_PAUSE = False
    # A kill or a crash of this script must still close the title's pause: SIGTERM and SIGHUP end it through the
    # finally below, as Ctrl-C does (kstuffctl's watchdog resumes kstuff anyway once the title is gone).
    def _end(signum, _frame):
        raise SystemExit(f"run-title.py: signal {signum}")
    signal.signal(signal.SIGTERM, _end)
    signal.signal(signal.SIGHUP, _end)
    kstuff_resume("before closing the title")
    print(ctl(f"kill {title}"))
    ended = False
    try:
        if not a.no_upload:
            upload(a.folder, remote)
        ensure_klog()
        start = os.path.getsize(KLOG)
        time.sleep(1)
        # A paused kstuff refuses fake-signed launches (0x80020008), whoever paused it.
        kstuff_resume("before the launch")
        print(ctl(f"launch {title}"))
        deadline, seen, launched, attempts, paused = time.time() + a.timeout, 0, time.time(), 1, False
        while time.time() < deadline:
            time.sleep(1)
            with open(KLOG, "rb") as fh:
                fh.seek(start)
                text = fh.read().decode(errors="replace")
            # "SIGSEGV:       normal" is a line of the Mono banner the system UI prints when it starts
            # (it restarts when the console finds it unresponsive): not a crash of the title.
            lines = [l for l in text.splitlines()
                     if f"[{a.tag}" in l or ("SIGSEGV" in l and "SIGSEGV:  " not in l) or "signal:" in l or "GPU fault" in l
                     or "Killing Shell UI" in l or "suspending " + title in l or "Start resuming" in l]
            for l in lines[seen:]:
                print(l[:300])
            seen = len(lines)
            if seen == 0 and time.time() - launched > 20 and attempts < 3:
                if a.tag != "mkw" and title == "PPSA99203":
                    print(f"note: the port logs with the tag 'mkw', not '{a.tag}'")
                print("no output from the title yet; launching again")
                kstuff_resume("before launching again")
                print(ctl(f"launch {title}"))
                launched, attempts = time.time(), attempts + 1
            if any(f"[{a.tag}] done" in l or ("SIGSEGV" in l and "SIGSEGV:  " not in l) or "signal:" in l for l in lines):
                ended = True
                break
            # The title is up (its modules loaded): kstuff paused from here on, while it runs (kstuffctl refuses
            # unless the title is the running application, and resumes once it is not).
            if KSTUFF_PAUSE and not paused and any(f"[{a.tag}" in l and a.kstuff_ready in l for l in lines):
                print(kstuff(f"kstuff pause {title}"))
                paused = True
        if not ended:
            print(f"timed out after {a.timeout} s")
        time.sleep(1)
        if a.pull:
            pull(remote, a.pull, os.path.join(ROOT, "logs", title))
    finally:
        # Titles do not exit by themselves (exit() is killed with SIGSYS and reported as a crash);
        # ending them through the control service is clean. kstuff is resumed first, so the title ends as it began.
        kstuff_resume("before closing the title")
        print(ctl(f"kill {title}"))
        print(ctl("status"))
        if KSTUFF_PAUSE:
            print(kstuff("kstuff status"))
    return 0 if ended else 1


if __name__ == "__main__":
    sys.exit(main())
