#!/usr/bin/env python3
"""Runs the launch-matrix fixture and diffs each resolved plan against its golden.

    tools/launch_matrix.py            # verify (non-zero exit on any difference)
    tools/launch_matrix.py --update   # re-record the goldens, then read the diff

The fixture is generated fresh into a throwaway data dir every run, so the result depends on the engine and on
tests/fixtures/launchmatrix/make_fixture.py — never on the machine's real library, the network, or what was
installed yesterday. A golden diff is the review: it names exactly which plans a change moved.

WHAT THIS COVERS: two layers. The PLAN goldens are node lowering, closure, variable resolution, runner
selection and chaining, persistence classification, and the ordered layer list a mount is built from. The
RUNTIME golden goes further and actually launches: the mount composes, edits and patches apply, and a probe
process runs inside it and reports what it can see. The deltas are REAL (generated and verified by
vg_make_delta) and the BinaryPatch target is a real PE32, so byte reconstruction and patching are exercised.

NOT covered: wine. The runners are native, so PrefixRoot is empty, DLLOverrides resolves to [] and neither
prefix generation nor registry application is reached.
"""
import argparse, json, os, re, shutil, subprocess, sys, tempfile

ROOT     = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FIXTURE  = os.path.join(ROOT, "tests", "fixtures", "launchmatrix")
GOLDEN   = os.path.join(FIXTURE, "golden")
BINARY   = os.path.join(ROOT, "build", "VidyaGod")

#The runtime probe's report, delimited so the surrounding launch log never reaches the golden.
#Every launchable that is meant to RUN, not just resolve. lm_run_chained goes through a two-hop runner
#chain, where the environment is assembled in a different order — a property no plan can show.
#(node, entry label): the entry is a ticked graft's (a mod loader) — it runs over the variant's mount. None = the
#row's own game entry.
#(lm_graft_entry is a graft with an entry: a row of its own, lm_run with it applied, its entry the one that runs.)
RUN_CASES = [("lm_run", None), ("lm_run_chained", None), ("lm_inherits", None), ("lm_graft_entry", None), ("lm_removals", None)]
ENTRY_CASES = []
#Variants the engine must REFUSE (a requirement fails): the resolve exits non-zero and says why.
BLOCKED = {"lm_blocked": "is blocked"}
RUN_BEGIN = "=== argv"
RUN_END   = "=== done"

#Values that are a property of the MACHINE or the run, not of the package. Left in, every golden would differ on
#every computer and the harness would be noise.
VOLATILE_VARS = ("VIDYAGOD_SELF_NAME", "VIDYAGOD_SELF_VIP", "VIDYAGOD_PEER_NAMES",
                 "VIDYAGOD_PEER_VIPS", "VIDYAGOD_SUBNET",
                 "ScreenWidth", "ScreenHeight")   # the machine's display (the dump's built-in variable map)

def launchables(bundle):
    #A launchable is a VARIANT — a node on the shelf; its entry may be its own or folded from what it contains.
    #Derived, not listed, so a variant added to the fixture is covered without touching this script.
    out = []
    for f in os.listdir(bundle):
        if f.endswith(".json"):
            with open(os.path.join(bundle, f)) as F:
                n = json.load(F)
            if isinstance(n, dict) and n.get("VARIANT"):
                out.append(n["LABEL"])
    return sorted(out)

def case_name(node, entry):
    return f"{node}@{entry}" if entry else node

def entry_args(entry):
    return ["--entrypoint", entry] if entry else []

def normalise(obj, data_dir):
    """Strip everything that is a property of WHERE this ran rather than WHAT was resolved."""
    subs = [(data_dir, "<DATA>"), (ROOT, "<REPO>"), (os.path.expanduser("~"), "<HOME>")]
    def walk(o):
        if isinstance(o, dict):
            out = {}
            for k, v in o.items():
                out[k] = "<volatile>" if k in VOLATILE_VARS else walk(v)
            return out
        if isinstance(o, list):
            return [walk(v) for v in o]
        if isinstance(o, str):
            s = o
            for frm, to in subs:
                if frm:
                    s = s.replace(frm, to)
            #Temp roots carry a per-run component even inside <DATA>.
            s = re.sub(r"/tmp/[^/\s\"]*", "<TMP>", s)
            return s
        return o
    return walk(obj)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--update", action="store_true", help="re-record the goldens instead of verifying")
    ap.add_argument("--keep", action="store_true", help="keep the generated data dir and print its path")
    #Passed by ctest as $<TARGET_FILE:...> so the harness always tests THIS build tree. The defaults are for
    #running it by hand from the repo root.
    ap.add_argument("--binary", default=BINARY, help="the VidyaGod binary to exercise")
    ap.add_argument("--make-delta", default=None, help="the vg_make_delta binary the fixture generates with")
    args = ap.parse_args()

    binary = os.path.abspath(args.binary)
    if not os.path.isfile(binary):
        print(f"build the app first: {binary} is missing", file=sys.stderr)
        return 2

    data = tempfile.mkdtemp(prefix="vglm", dir="/tmp")   # short: a unix socket path caps near 108 bytes
    try:
        env = dict(os.environ)
        if args.make_delta: env["VG_MAKE_DELTA"] = os.path.abspath(args.make_delta)
        gen = subprocess.run([sys.executable, os.path.join(FIXTURE, "make_fixture.py"), data],
                             capture_output=True, text=True, env=env)
        if gen.returncode != 0:
            print(gen.stderr, file=sys.stderr); return 2
        bundle = next(os.path.join(data, "fixture", d) for d in os.listdir(os.path.join(data, "fixture")))

        os.makedirs(GOLDEN, exist_ok=True)
        failures, checked = [], 0
        for node, entry in [(n, None) for n in launchables(bundle)] + ENTRY_CASES:
            name = case_name(node, entry)
            #--bypass-single-instance-lock so the harness runs while the GUI is open; the lock is about one
            #app owning the real data dir, and this run owns a throwaway one.
            try:
                run = subprocess.run([binary, "--bypass-single-instance-lock", "--data-dir", data,
                                      "--resolve-only", node] + entry_args(entry),
                                     capture_output=True, text=True, timeout=300)
            except subprocess.TimeoutExpired:
                #A hung resolve is a result, not a crash in the harness: report it the way every other failure
                #is reported instead of unwinding out of main() with a traceback.
                failures.append(f"{name}: resolve TIMED OUT after 300s")
                continue
            dump = os.path.join(data, f"vg_resolve_{node}.json")
            if node in BLOCKED:
                checked += 1
                if run.returncode == 0 or os.path.isfile(dump) or BLOCKED[node] not in run.stdout + run.stderr:
                    failures.append(f"{name}: must be REFUSED ('{BLOCKED[node]}') — exit {run.returncode}, dump "
                                    f"{'written' if os.path.isfile(dump) else 'absent'}")
                continue
            if run.returncode != 0 or not os.path.isfile(dump):
                failures.append(f"{name}: resolve FAILED (exit {run.returncode})")
                tail = [l for l in run.stdout.splitlines() if "[ERR" in l][-3:]
                failures += [f"    {l}" for l in tail]
                continue
            with open(dump) as F:
                got = normalise(json.load(F), data)
            text = json.dumps(got, indent=2, sort_keys=True) + "\n"
            gpath = os.path.join(GOLDEN, f"{name}.json")
            checked += 1
            if args.update:
                with open(gpath, "w") as F: F.write(text)
                continue
            if not os.path.isfile(gpath):
                failures.append(f"{name}: NO GOLDEN — run with --update and review the new file")
                continue
            with open(gpath) as F: want = F.read()
            if want != text:
                import difflib
                d = list(difflib.unified_diff(want.splitlines(True), text.splitlines(True),
                                              f"golden/{name}.json", "resolved", n=2))
                failures.append(f"{name}: PLAN CHANGED ({sum(1 for l in d if l.startswith(('+','-')) and not l.startswith(('+++','---')))} line(s))")
                failures += ["    " + l.rstrip("\n") for l in d[:40]]

        #--offline: a headless run that must not bring the node up (a resolve sweep over a whole library). The node
        #creates its repo under the data dir when it starts, so after an offline resolve there must be none.
        if not args.update:
            node = next(n for n in launchables(bundle) if n not in BLOCKED)
            shutil.rmtree(os.path.join(data, "IPFS"), ignore_errors=True)
            run = subprocess.run([binary, "--bypass-single-instance-lock", "--offline", "--data-dir", data,
                                  "--resolve-only", node], capture_output=True, text=True, timeout=300)
            checked += 1
            if run.returncode != 0 or not os.path.isfile(os.path.join(data, f"vg_resolve_{node}.json")):
                failures.append(f"--offline resolve of {node} FAILED (exit {run.returncode})")
            elif os.path.exists(os.path.join(data, "IPFS")):
                failures.append(f"--offline resolve of {node} started the IPFS node (it created {data}/IPFS)")

        #--instance names an EXISTING instance: an unknown one is refused (a typo must not run a fresh, empty instance
        #and create it on the first save), and the default one a never-played game will get is accepted.
        if not args.update:
            node = next(n for n in launchables(bundle) if n not in BLOCKED)
            for inst, want_ok in (("NoSuchInstance", False), ("DefaultInstance", True)):
                run = subprocess.run([binary, "--bypass-single-instance-lock", "--offline", "--data-dir", data,
                                      "--resolve-only", node, "--instance", inst], capture_output=True, text=True, timeout=300)
                checked += 1
                if (run.returncode == 0) != want_ok:
                    failures.append(f"--instance {inst}: exit {run.returncode}, expected {'success' if want_ok else 'a refusal'}")

        for node, entry in RUN_CASES:
            name = case_name(node, entry)
            # ---- the RUNTIME case: mount for real, run the probe, golden what it saw ------------------------
            # The plan goldens above stop at resolution. This one actually composes the mount, applies the edits
            # and patches, starts a process inside it, and records what that process could see — which is the only
            # way to catch a plan that is perfectly correct and mounts to the wrong thing.
            try:
                run = subprocess.run([binary, "--bypass-single-instance-lock", "--data-dir", data,
                                      "--node", node] + entry_args(entry),
                                     capture_output=True, text=True, timeout=600)
            except subprocess.TimeoutExpired:
                failures.append(f"{name}: the run TIMED OUT after 600s — the probe never finished")
                run = None
            #The plan loop checks the exit code; this one did not, so a run that printed a good report and then
            #failed during teardown compared clean and the harness said "match".
            if run is not None and run.returncode != 0:
                failures.append(f"{name}: the run exited {run.returncode}")
                failures += ["    " + l for l in run.stdout.splitlines() if "[ERR" in l][-4:]
            #The game ran on the sandbox's own mount; the host's, which teardown captures through, is mounted uncached
            #(else its kernel answers from what it saw before the game wrote: a new save missing, a folder's old list).
            if run is not None and "(uncached: the game runs on the sandbox's own mount of it)" not in run.stdout + run.stderr:
                failures.append(f"{name}: the runtime's host mount was not mounted uncached (teardown may read it stale)")
            report = []
            inside = False
            for line in (run.stdout.splitlines() if run else []):
                if line.startswith(RUN_BEGIN): inside = True
                if inside: report.append(line)
                if line.startswith(RUN_END):   inside = False
            rpath = os.path.join(GOLDEN, f"{name}.runtime.txt")
            if not report:
                failures.append(f"{name}: the probe produced NO report — it never ran inside the mount")
                failures += ["    " + l for l in (run.stdout.splitlines() if run else []) if "[ERR" in l][-4:]
            #A partial report from a run that then DIED is not an observation. Guarding only on "the report is
            #empty" left the other shape open: the probe printed some of its report, exited non-zero, and
            #--update rewrote the goldens from it while printing that it had left them alone.
            elif run.returncode != 0:
                pass
            else:
                #INSIDE the else on purpose. Left outside, a run that produced no report fell through to the
                #recorder with `text` still holding the PREVIOUS iteration's value — so `--update` wrote the
                #last plan's JSON into the runtime golden and exited 0. On any machine where the mount or the
                #probe cannot run (no FUSE, no user namespaces, CI), re-recording poisoned the committed
                #artifact and said "recorded".
                #What the launcher said about the probe's private home at teardown: the file the probe left there
                #must be named (a lost save is a warning, never silence). Timestamps and colour codes stripped.
                report.append("=== launcher: the private home at teardown")
                report += ["  " + re.sub(r"^.*?\] ContainerWrapper::Cleanup ", "", re.sub(r"\x1b\[[0-9;]*m", "", l)).strip()
                           for l in (run.stdout + run.stderr).splitlines() if "ContainerWrapper::Cleanup Private home:" in l]
                #How the launcher applied the binary patches: served as the mount reads the files (nothing copied), or written.
                report.append("=== launcher: binary patches")
                report += ["  " + re.sub(r"^.*?\] BinaryPatch::ProcessBinaryPatches ", "", re.sub(r"\x1b\[[0-9;]*m", "", l)).strip()
                           for l in (run.stdout + run.stderr).splitlines() if "served at read time" in l]
                text = "\n".join(normalise({"r": report}, data)["r"]) + "\n"
                if args.update:
                    with open(rpath, "w") as F: F.write(text)
                else:
                    checked += 1
                    want = open(rpath).read() if os.path.isfile(rpath) else None
                    if want is None:
                        failures.append(f"{name} runtime: NO GOLDEN — run with --update and review it")
                    elif want != text:
                        import difflib
                        d = list(difflib.unified_diff(want.splitlines(True), text.splitlines(True),
                                                      f"golden/{name}.runtime.txt", "observed", n=2))
                        failures.append(f"{name} runtime: WHAT THE GAME SEES CHANGED")
                        failures += ["    " + l.rstrip("\n") for l in d[:60]]

        #After a run, what the package KEEPs is in the user's data. A kept DIR is the user's own folder during the run
        #(the probe's save lands there directly); a kept FILE is captured as the runtime comes down — the edited
        #config.ini, stored under its NAME. (The CLI used to skip the capture after a run.)
        if not args.update:
            checked += 1
            home = os.path.join(data, "USERDATA", "90000000000001", "DefaultInstance")
            saved = os.path.join(home, "Saves", "save.txt")
            if not os.path.isfile(saved) or open(saved).read().strip() != "written by the probe":
                failures.append("KEEP dir: the probe's game/saves/save.txt is not in USERDATA after the run")
            config = os.path.join(home, "Config")
            if not os.path.isfile(config) or "FromVar=hello-beta" not in open(config).read():
                failures.append("KEEP file not captured: the edited config.ini is not in USERDATA as 'Config' after the run")
            #A DRY RUN keeps nothing: the probe writes into the kept folder and the edits write the kept file, and neither
            #reaches USERDATA (kept folders mount read-only, teardown stores nothing).
            for P in (saved, config):
                if os.path.exists(P): os.remove(P)
            node, entry = RUN_CASES[0]
            run = subprocess.run([binary, "--bypass-single-instance-lock", "--data-dir", data, "--node", node, "--dry-run"]
                                 + entry_args(entry), capture_output=True, text=True, timeout=600)
            checked += 1
            if run.returncode != 0:
                failures.append(f"dry run: the run exited {run.returncode}")
            if "=== done" not in run.stdout:
                failures.append("dry run: the probe never ran")
            if os.path.exists(saved):
                failures.append("dry run KEPT the probe's save (game/saves/save.txt is in USERDATA)")
            if os.path.exists(config):
                failures.append("dry run KEPT the edited config.ini (USERDATA 'Config')")

        #The sandbox is MANDATORY: on a machine that can't start it, a launch is REFUSED — it exits non-zero, the game
        #never runs (no probe report), and the failure names the missing sandbox. bwrap is hidden from the run by a PATH
        #holding everything the real PATH does except bwrap.
        if not args.update and sys.platform.startswith("linux"):
            nobwrap = tempfile.mkdtemp(prefix="vg_nobwrap_")
            for d in os.environ.get("PATH", "").split(os.pathsep):
                if not os.path.isdir(d): continue
                for e in os.listdir(d):
                    if e != "bwrap" and not os.path.lexists(os.path.join(nobwrap, e)):
                        os.symlink(os.path.join(d, e), os.path.join(nobwrap, e))
            node, entry = RUN_CASES[0]
            try:
                run = subprocess.run([binary, "--bypass-single-instance-lock", "--data-dir", data,
                                      "--node", node] + entry_args(entry), env={**os.environ, "PATH": nobwrap},
                                     capture_output=True, text=True, timeout=600)
                checked += 1
                if run.returncode == 0:
                    failures.append(f"no sandbox: {node} launched anyway (exit 0)")
                elif RUN_BEGIN in run.stdout:
                    failures.append(f"no sandbox: {node}'s game RAN unsandboxed")
                elif "bubblewrap" not in run.stdout + run.stderr:   # the refusal is an [ERR] line (stderr)
                    failures.append(f"no sandbox: the refusal of {node} does not name the missing sandbox")
                #A refused launch had already MOUNTED its runtime; it must take it down like any other exit.
                left = [l.split()[1] for l in open("/proc/mounts") if "vidyagodfs" in l and "90000000000001" in l]
                if left:
                    failures.append(f"no sandbox: the refused launch left its mount up: {left[0]}")
                    for m in left: subprocess.run(["fusermount3", "-u", "-z", m])
            except subprocess.TimeoutExpired:
                failures.append(f"no sandbox: {node} TIMED OUT instead of being refused")
            finally:
                shutil.rmtree(nobwrap, ignore_errors=True)

        if args.update:
            #A re-record that could not produce something is a FAILURE, not a quiet partial success. Reporting
            #"recorded" while a runtime node never ran is how a machine that cannot mount (no FUSE, no user
            #namespaces, CI) ends up committing goldens it never actually observed.
            if failures:
                print("\n".join(failures))
                print(f"\nNOT fully recorded — {os.path.relpath(GOLDEN, ROOT)} was left as it was for whatever "
                      f"could not be produced.")
                return 1
            print(f"recorded {checked} plan golden(s) + the runtime report(s) in {os.path.relpath(GOLDEN, ROOT)}")
            return 0
        if failures:
            print("\n".join(failures))
            print(f"\nlaunch matrix: {len(failures and [f for f in failures if not f.startswith('    ')])} "
                  f"of {checked} plan(s) differ")
            return 1
        print(f"launch matrix: {checked} plan(s) match golden")
        return 0
    finally:
        if args.keep: print(f"data dir kept: {data}")
        else:         shutil.rmtree(data, ignore_errors=True)

if __name__ == "__main__":
    sys.exit(main())
