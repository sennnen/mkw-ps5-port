"""Set the game up on the player's machine from their own copy: check it, copy it, build the game code, translate the
shaders and write the 720p resolution overlay, into the folder of the executable.

Why: nothing of the game ships with the port. The start screen (runtime/ui/launcher/launcher.cpp) runs this with the Python of
the player's package and shows its progress; the same steps run from a source checkout with the system's tools. The
order follows totk-pc-recomp's installer (docs/installer.md, MIT): check before writing, one key per step so a
cancelled or failed run resumes from the last finished step.

Steps, into --game (the folder of mkw / mkw.exe):
  check     exefs/main is MKW 1.0.0 (NSO build id), the RomFS has at least 95 % of its 205 660 files
  exefs     exefs/ copied (40 MB)
  romfs     romfs/ copied (23 GB), or --romfs link: its path written to mkw.ini (romfs = ...)
  generate  recomp/gen.py: the game code as C, in <game>/setup-work
  compile   that C with the package's zig (or clang) into mkwgame.so / mkwgame.dll
  shaders   the SM86 spec built here from NVIDIA's nvdisasm (sm86/spec/spec.py, into sm86/; never shipped), then
            tools/shaders/extract.py and translate.py into spirv/
  warm      the game run once for a minute: the driver's pipeline cache and the pipeline keys for the first start
  cleanup   setup-work removed

Output: one event per line on stdout, for the start screen: "step <name>", "progress <done> <total>", "skip <name>",
"done", "error <name> <message>". Exit codes: 0 done, 1 failed, 2 bad command line.

Usage: python prepare.py --source DIR --game DIR [--romfs copy|link] [--jobs N] [--cc CMD] [--glslc PATH]
                         [--target linux|windows]
Without --source (the launcher after an update, tools/prepare/update.py): the copy and the RomFS mode of the last
setup in --game, from its setup-state.json; only the steps whose key changed run again.
"""

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]  # the repository, or the package's setup/src
sys.path.insert(0, str(ROOT / "tools/build"))
import build  # (GEN_FLAGS, module_glue, game_id: the same game code as build.py --dist)

sys.path.insert(0, str(Path(__file__).resolve().parent))
from machine import (
    Failed,
    crt_link,
    crt_spec,
    default_cc,
    default_glslc,
    mem_gb,
    own_children,
    package_dir,
    shader_jobs,
    tool_env,
)

PREP_VERSION = 1  # bump when a step's output changes meaning: every step runs again
MAIN_BUILD_ID = "9e244438c3d8ef1c"  # MKW 1.0.0 exefs/main, the first 8 bytes of the NSO build id at 0x40
ROMFS_FILES = 205_660  # files of the 1.0.0 RomFS (06/11/2026)
ROMFS_MARGIN = 0.95  # a few short still passes: some dumping tools skip empty files
STEPS = ("check", "exefs", "romfs", "generate", "compile", "shaders", "warm", "cleanup")
LINK_TIMEOUT = 30 * 60  # far past a slow link: only a hung linker (issue #2: "stuck" after the last object)
WARM_SECONDS = 60  # the driver cache is saved every 20 s and the pipeline keys every 2 (vk_pipeline.c, vk_pipe_keys.c)


def emit(*words: object) -> None:
    print(*words, flush=True)
    print(*words, file=sys.stderr)


# ---- check
def find_game(src: Path) -> tuple[Path, Path]:
    """exefs/ and romfs/ in src or up to two levels below it."""
    for depth in range(3):
        for d in [src, *src.glob("/".join(["*"] * depth))] if depth else [src]:
            if (d / "exefs/main").is_file() and (d / "romfs").is_dir():
                return d / "exefs", d / "romfs"
    raise Failed(f"no exefs/main and romfs/ in {src}")


def count_files(top: Path, enough: int) -> int:
    n = 0
    for _, _, files in os.walk(top):
        n += len(files)
        if n >= enough:
            break
    return n


def check(src: Path) -> tuple[Path, Path]:
    exefs, romfs = find_game(src)
    head = (exefs / "main").read_bytes()[:0x48]
    if head[:4] != b"NSO0":
        raise Failed(f"{exefs / 'main'} is not an NSO: decrypted exefs needed")
    got = head[0x40:0x48].hex()
    if got != MAIN_BUILD_ID:
        raise Failed(f"exefs/main is not Mario Kart World 1.0.0 (build id {got})")
    need = int(ROMFS_FILES * ROMFS_MARGIN)
    n = count_files(romfs, need)
    if n < need:
        raise Failed(f"the RomFS has {n} files, 1.0.0 has {ROMFS_FILES}: an incomplete copy")
    return exefs, romfs


# ---- copies
def copy_tree(src: Path, dst: Path, total: int) -> None:
    """src into dst, file by file, with progress; files already there with the same size are kept (resume)."""
    done = 0
    for d, _, files in os.walk(src):
        out = dst / Path(d).relative_to(src)
        out.mkdir(parents=True, exist_ok=True)
        for f in files:
            s, t = Path(d, f), out / f
            if not (t.is_file() and t.stat().st_size == s.stat().st_size):
                part = t.with_name(t.name + ".part")
                shutil.copyfile(s, part)
                part.replace(t)
            done += 1
            if done % 500 == 0 or done == total:
                emit("progress", done, total)


def ini_set(ini: Path, key: str, value: str) -> None:
    """key = value in mkw.ini (runtime/core/base/cfg.c format), replacing a line with that key."""
    lines = ini.read_text(encoding="utf-8").splitlines() if ini.is_file() else []
    norm = key.upper().removeprefix("MKW_")
    keep = [ln for ln in lines if ln.split("=", 1)[0].strip().upper().removeprefix("MKW_") != norm]
    ini.write_text("\n".join([*keep, f"{key} = {value}"]) + "\n", encoding="utf-8")


# ---- the game code
def run(cmd: list[str], env: dict[str, str] | None = None, progress_prefix: str = "") -> None:
    """A tool's run; its 'progress n total' lines (translate.py) pass through, the rest goes to stderr."""
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    tail = []
    for line in p.stdout:
        if progress_prefix and line.startswith(progress_prefix):
            emit(line.strip())
        else:
            sys.stderr.write(line)
            tail = (tail + [line.strip()])[-5:]
    if p.wait():
        raise Failed(f"{Path(cmd[1] if len(cmd) > 1 else cmd[0]).name} failed: {' / '.join(tail)}")


def generate(exefs: Path, work: Path, jobs: int) -> None:
    gen = work / "generated"
    run([sys.executable, str(ROOT / "recomp/gen.py"), "--exefs", str(exefs), "--out", str(gen), "--jobs", str(jobs),
         "--patches", str(ROOT / "recomp/patches-mkw.txt")])  # fmt: skip


def compile_game(game: Path, exefs: Path, work: Path, cc: list[str], target: str, jobs: int) -> None:
    gen, obj = work / "generated", work / "obj"
    windows = target == "windows"
    flags = [*build.GEN_FLAGS, *([] if windows else ["-fPIC"])]
    if Path(cc[0]).stem == "zig":
        # zig cc turns -O1 into -O2 with both vectorizers, keeps frame pointers, adds debug info and UBSan, and spells
        # the CPU its own way: 182 126 instructions on a chunk clang -O1 makes in 150 969. With these, 150 745 (the
        # rest is LLVM 22 against 23), as SavageWindRecomp's GAMELIB_ZIGFLAGS (runtime/gamebuild.c, MIT).
        flags = [f.replace("-march=x86-64-v3", "-mcpu=x86_64_v3") for f in flags]
        flags += ["-Xclang", "-O1", "-fno-vectorize", "-fno-slp-vectorize", "-fomit-frame-pointer", "-g0",
                  "-fno-sanitize=all"]  # fmt: skip
    srcs = sorted(p for mod in build.MODULES for p in (gen / mod).glob("*.c"))
    obj.mkdir(parents=True, exist_ok=True)
    (obj / "modules.c").write_text(build.module_glue(gen, exefs, True))
    gid = f'-DRT_GAME_ID="{build.game_id()}"'
    # every folder with a runtime header the package carries (runtime/cpu, runtime/core/boot for gamelib.h), as build.py
    # does: a fixed list missed gamelib.h when it moved to core/boot (issue #1, v0.1.1)
    inc = [f"-I{d}" for d in sorted({p.parent for p in (ROOT / "runtime").rglob("*.h")})] + [f"-I{gen}"]
    jobs_c = [(src, obj / f"{src.parent.name}_{src.stem}.o", [*flags, f"-I{ROOT / 'runtime/cpu'}"]) for src in srcs]
    jobs_c.append((obj / "modules.c", obj / "modules.o", [*flags, gid, *inc]))
    total, done = len(jobs_c) + 1, 0  # the link is the last unit: a progress bar full before it hid it (issue #2)
    extra = [str(package_dir(game) / "lib/libmkw.dll.a")] if windows else ["-Wl,-z,noexecstack"]

    def one(job: tuple[Path, Path, list[str]]) -> str:
        src, out, f = job
        if out.is_file() and out.stat().st_mtime >= src.stat().st_mtime:
            return ""
        r = subprocess.run(
            [*cc, "-std=gnu11", *f, "-c", str(src), "-o", str(out)], capture_output=True, text=True, check=False
        )
        return "" if not r.returncode else f"{src.name}: {r.stderr.strip()[-300:]}"

    lib = game / ("mkwgame.dll" if windows else "mkwgame.so")
    part = lib.with_name(lib.name + ".part")
    rsp = obj / "link.rsp"  # ~360 objects: past the Windows command line limit
    link = crt_link(game, cc, lib, part, obj, [f"@{rsp}", *extra]) if windows else None
    with ThreadPoolExecutor(jobs) as pool:
        # first, so it runs beside the compiles; not needed with the package's prebuilt C runtime (crt_link)
        probe = None if link else pool.submit(probe_link, cc, obj, windows)
        for err in pool.map(one, jobs_c):
            if err:
                raise Failed(f"compiling the game code failed: {err}")
            done += 1
            emit("progress", done, total)
        if probe:
            probe.result()
    objs = [str(o) for _, o, _ in jobs_c]
    rsp.write_text("\n".join(f'"{o}"' for o in objs).replace("\\", "/"))
    t0 = time.monotonic()
    try:
        r = subprocess.run(link or [*cc, "-shared", "-o", str(part), f"@{rsp}", *extra], capture_output=True,
                           text=True, check=False, timeout=LINK_TIMEOUT)  # fmt: skip
    except subprocess.TimeoutExpired as e:
        raise Failed(f"linking the game code took over {LINK_TIMEOUT // 60} min: {tail_of(e.stderr)}") from None
    print(f"link: {time.monotonic() - t0:.1f} s, rc {r.returncode}\n{r.stderr}", file=sys.stderr)
    if r.returncode:
        raise Failed(f"linking the game code failed: {r.stderr.strip()[-300:]}")
    part.replace(lib)
    emit("progress", total, total)
    (game / "mkwgame.id").write_text(build.game_id())  # runtime/core/boot/gamelib.c rt_game_present


def probe_link(cc: list[str], obj: Path, windows: bool) -> None:
    """A one-function library linked while the game code compiles: zig builds its libc and compiler_rt for the target
    on its first link (11.7 s for Linux, 22 s for Windows on 12 cores, 09/11/2026), silent after the last object, and
    caches them; this pays it in parallel. A failure is only logged: the real link reports its own."""
    src, lib = obj / "probe.c", obj / ("probe.dll" if windows else "probe.so")
    src.write_text("int probe(void) { return 0; }\n")
    t0 = time.monotonic()
    r = subprocess.run([*cc, "-shared", "-o", str(lib), str(src)], capture_output=True, text=True, check=False)
    print(f"link probe: {time.monotonic() - t0:.1f} s, rc {r.returncode}\n{r.stderr}", file=sys.stderr)


def tail_of(out: str | bytes | None) -> str:
    text = out.decode(errors="replace") if isinstance(out, bytes) else out or ""
    return text.strip()[-300:] or "no output"


# ---- shaders and the overlay
def translator_key() -> str:
    """The shader step's key: every file the translation's output depends on (the translator, the decoder, extract.py
    and translate.py), as translate.py's translator_hash minus the spec, which this step builds. With translate.py
    alone, an update that changed only sm86/translate kept the old SPIR-V (#26: 0.1.7's translator fixes and the
    position default never reached a set-up game)."""
    h = hashlib.sha256()
    files = sorted((ROOT / "sm86/translate").rglob("*.py")) + sorted((ROOT / "sm86/decode").rglob("*.py"))
    for f in [*files, ROOT / "tools/shaders/extract.py", ROOT / "tools/shaders/translate.py"]:
        h.update(f.read_bytes())
    return h.hexdigest()[:16]


def sm86_spec(game: Path, work: Path, cc: list[str]) -> Path:
    """The spec translate.py decodes with: a source checkout's own build/sm86, else built once into <game>/sm86."""
    for spec in (ROOT / "build/sm86/instructions.json", game / "sm86/instructions.json"):
        if spec.is_file():
            return spec
    crt = crt_spec(game, cc)  # spec.py links a DLL too on Windows: without it, zig builds its libc there (issue #2)
    run(spec_command(game, work, cc, crt))
    return game / "sm86/instructions.json"


def spec_command(game: Path, work: Path, cc: list[str], crt: Path | None) -> list[str]:
    """spec.py's command line; the compiler goes as JSON, whose paths may have spaces (issue #29)."""
    return [sys.executable, str(ROOT / "sm86/spec/spec.py"), "--out", str(game / "sm86"), "--cache",
            str(work / "nvidia"), "--cc", json.dumps(cc), *(["--crt", str(crt)] if crt else [])]  # fmt: skip


def shaders(exefs: Path, romfs: Path, game: Path, work: Path, glslc: str, jobs: int, cc: list[str]) -> None:
    spec = sm86_spec(game, work, cc)
    sh = work / "shaders"
    run([sys.executable, str(ROOT / "tools/shaders/extract.py"), "--romfs", str(romfs), "--exefs", str(exefs),
         "--out", str(sh)])  # fmt: skip
    while True:
        try:
            run([sys.executable, str(ROOT / "tools/shaders/translate.py"), "--shaders", str(sh),
                 "--out", str(game / "spirv"), "--glslc", glslc, "--no-validate", "--progress", "--jobs", str(jobs),
                 "--spec", str(spec)], env=tool_env(glslc), progress_prefix="progress")  # fmt: skip
            break
        except Failed as e:
            # A worker that dies (the system ends it when memory runs out) breaks the whole pool (issue #24,
            # BrokenProcessPool). What is translated stays (translate.py resumes); half the workers need half the memory.
            if "BrokenProcessPool" not in str(e) or jobs == 1:
                raise
            jobs = max(1, jobs // 2)
            print(f"shaders: a worker ended abruptly, again with {jobs} workers", file=sys.stderr)
    for p in (game / "spirv").glob("*.glsl"):  # the runtime reads .spv and .res.json; the GLSL only made them
        p.unlink()


def warm(game: Path, work: Path) -> None:
    """The game run once to its title, so the first real start finds pipeline-cache.bin and pipeline-keys.bin. Its
    saves go to a scratch profile: the player's first start stays a first start. The window opens without taking focus
    and without sound; the run is ended after WARM_SECONDS."""
    exe = game / ("mkw.exe" if os.name == "nt" else "mkw")
    env = dict(os.environ, MKW_LAUNCHED="1", MKW_ASSUME_FOCUS="1", MKW_AUDIO="none",
               MKW_PROFILE_DIR=str(work / "warm-profile"))  # fmt: skip
    p = subprocess.Popen([str(exe)], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for t in range(WARM_SECONDS):
        if p.poll() is not None:
            raise Failed(f"the game stopped while warming up (exit {p.returncode}); its log is in {game / 'logs'}")
        emit("progress", t, WARM_SECONDS)
        time.sleep(1)
    p.terminate()
    try:
        p.wait(10)
    except subprocess.TimeoutExpired:
        p.kill()
    emit("progress", WARM_SECONDS, WARM_SECONDS)


def load_state(game: Path) -> dict:
    p = game / "setup-state.json"
    try:
        s = json.loads(p.read_text())
    except OSError, ValueError:
        return {"done": {}}
    return s if s.get("version") == PREP_VERSION else {"done": {}}


def save_state(game: Path, state: dict) -> None:
    state["version"] = PREP_VERSION
    p = game / "setup-state.json"
    p.with_suffix(".tmp").write_text(json.dumps(state, indent=1))
    p.with_suffix(".tmp").replace(p)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--source", type=Path, help="the folder with the player's exefs/ and romfs/ (default: the last's)")
    ap.add_argument("--game", type=Path, required=True, help="the folder of mkw / mkw.exe")
    ap.add_argument("--romfs", choices=("copy", "link"), help="(default: the last setup's, else copy)")
    ap.add_argument("--jobs", type=int, default=0, help="parallel jobs (default: from cores and memory)")
    ap.add_argument("--cc", help="the C compiler command (default: the package's zig cc, else clang)")
    ap.add_argument("--glslc", help="(default: the package's, else glslc on PATH)")
    ap.add_argument("--target", choices=("linux", "windows"), default="windows" if os.name == "nt" else "linux")
    args = ap.parse_args()
    own_children()
    game = args.game.resolve()
    state = load_state(game)
    if not args.source:  # the last setup's; before 0.1.5 the state kept them only in its keys
        last = state.get("source") or (str(Path(state["done"]["exefs"]).parent) if "exefs" in state["done"] else "")
        if not last:
            emit("error", "source", "no earlier setup in this folder: choose the folder of your copy")
            sys.exit(2)
        args.source = Path(last)
        args.romfs = args.romfs or state.get("romfs_mode") or state["done"].get("romfs", "copy").split(" ", 1)[0]
    args.romfs = args.romfs or "copy"
    src = args.source.resolve()
    state["source"], state["romfs_mode"] = str(src), args.romfs
    # The start screen reads only stdout: the tools' output and the timings go to logs/setup.log, the file a report
    # attaches (issue #2 had none to give).
    (game / "logs").mkdir(parents=True, exist_ok=True)
    sys.stderr = open(game / "logs/setup.log", "w", encoding="utf-8", buffering=1)  # noqa: SIM115
    print(f"setup: {' '.join(sys.argv)}", file=sys.stderr)
    jobs = args.jobs or max(1, min(os.cpu_count() or 1, int(mem_gb() * 0.6)))
    glslc = args.glslc or default_glslc(game)
    work = game / "setup-work"
    try:
        emit("step", "check")
        cc = args.cc.split() if args.cc else default_cc(game, args.target)
        exefs_src, romfs_src = check(src)
        romfs = game / "romfs" if args.romfs == "copy" else romfs_src
        keys = {
            "exefs": str(exefs_src),
            "romfs": f"{args.romfs} {romfs_src}",
            "generate": f"{build.game_id()} {exefs_src}",
            "compile": f"{build.game_id()} {exefs_src} {args.target}",
            "shaders": f"{exefs_src} {romfs_src} {translator_key()}",
            "warm": f"{build.game_id()} {romfs_src}",
        }
        for step in STEPS[1:]:
            key = keys.get(step, "")
            if step != "cleanup" and state["done"].get(step) == key:
                emit("skip", step)
                continue
            emit("step", step)
            if step == "exefs":
                copy_tree(exefs_src, game / "exefs", sum(1 for p in exefs_src.iterdir() if p.is_file()))
            elif step == "romfs":
                if args.romfs == "copy":
                    copy_tree(romfs_src, romfs, ROMFS_FILES)
                    ini_set(game / "mkw.ini", "romfs", "romfs")
                else:
                    ini_set(game / "mkw.ini", "romfs", str(romfs_src))
            elif step == "generate":
                generate(game / "exefs", work, jobs)
            elif step == "compile":
                compile_game(game, game / "exefs", work, cc, args.target, jobs)
            elif step == "shaders":
                shaders(game / "exefs", romfs, game, work, glslc, args.jobs or shader_jobs(), cc)
            elif step == "warm":
                warm(game, work)
            elif step == "cleanup":
                shutil.rmtree(work, ignore_errors=True)
            state["done"][step] = key
            save_state(game, state)
        emit("done")
    except Failed as e:
        emit("error", "failed", f"{e} (more in logs/setup.log)")
        sys.exit(1)
    except OSError as e:
        emit("error", "io", f"{e} (more in logs/setup.log)")
        sys.exit(1)


if __name__ == "__main__":
    main()
