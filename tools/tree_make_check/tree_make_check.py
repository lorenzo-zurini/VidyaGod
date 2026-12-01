#!/usr/bin/env python3
"""tree make, end to end (the .vgtz mutation run, 2026-11-28: no test ran it past its arguments).

    tree_make_check.py --binary <VidyaGod> [--keep DIR]

Builds targets and bases of every kind (folders with links, modes and nesting; STORE zips made on Unix and not, with
links, folders, deflated and out-of-order members; views over a toy content, a multi-extent file among them; deltas over
one base and over two), runs `tree make`, and checks each tree's table line by line, its refusals, and that a second
run writes the same bytes. Exit 1 on any mismatch."""
import argparse, hashlib, json, os, shutil, stat, struct, subprocess, sys, tempfile, zipfile

ap = argparse.ArgumentParser()
ap.add_argument("--binary", required=True)
ap.add_argument("--keep")
a = ap.parse_args()
W = a.keep or tempfile.mkdtemp(prefix="tree_make_check_")
os.makedirs(W, exist_ok=True)
FAIL = []


def run(*args, ok=True):
    r = subprocess.run([a.binary, *args], capture_output=True, text=True, cwd=W)
    if ok and r.returncode != 0:
        FAIL.append(f"{' '.join(args[:3])}: exit {r.returncode}: {(r.stderr or r.stdout).strip()[-300:]}")
    if not ok and r.returncode == 0:
        FAIL.append(f"{' '.join(args[:3])}: expected a refusal, it succeeded")
    return r


def P(*n): return os.path.join(W, *n)


def write(path, data, mode=None):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as f: f.write(data if isinstance(data, bytes) else data.encode())
    if mode is not None: os.chmod(path, mode)


def jsonfile(name, obj):
    write(P(name), json.dumps(obj)); return P(name)


def table(tree):
    r = run("tree", "ls", tree)
    return [l for l in r.stdout.splitlines() if l and not l.startswith(("VGTZ", "base\t", "entries", "bases"))]


def ops(tree): return {l.split("\t")[1]: l.split("\t")[0] for l in table(tree)}


def zip_store(path, members, unix=True):
    """members: (name, data | None for a folder | ('link', target) | ('deflate', data))"""
    with zipfile.ZipFile(path, "w") as z:
        for name, d in members:
            zi = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            zi.create_system = 3 if unix else 0
            if d is None: zi.external_attr = (0o40755 << 16) if unix else 0x10; z.writestr(zi, b""); continue
            if isinstance(d, tuple) and d[0] == "link":
                zi.external_attr = 0o120777 << 16; z.writestr(zi, d[1]); continue
            if isinstance(d, tuple) and d[0] == "deflate":
                zi.compress_type = zipfile.ZIP_DEFLATED; zi.external_attr = (0o100644 << 16) if unix else 0; z.writestr(zi, d[1]); continue
            zi.compress_type = zipfile.ZIP_STORED
            zi.external_attr = (0o100644 << 16) if unix else 0
            z.writestr(zi, d)


def expect(what, got, want):
    if got != want: FAIL.append(f"{what}: got {got!r}, want {want!r}")


big = bytes((i * 7 + i // 251) & 0xFF for i in range(300000))
text = "".join(f"key{i}=value {i}\n" for i in range(40))

# ---- 1. a zip base, a folder target: same / range / pieces / patch / new (text and binary), links, modes, nesting
zip_store(P("base.zip"), [("Game/", None), ("Game/game.exe", big), ("Game/config.ini", text), ("Game/data/", None),
                          ("Game/data/blob.bin", big[:200000]), ("Readme.TXT", "read me\n"),
                          ("Game/lnk", ("link", "game.exe")), ("Game/z.pak", ("deflate", b"z" * 5000)), ("a/b.bin", b"abcdef" * 1000)])
T = P("t1")
shutil.rmtree(T, ignore_errors=True)
write(os.path.join(T, "Game/game.exe"), big, 0o755)
write(os.path.join(T, "Game/config.ini"), text.replace("key7=value 7", "key7=CHANGED"))
write(os.path.join(T, "Game/data/blob.bin"), big[:100000] + bytes(8000) + big[100000:200000])
write(os.path.join(T, "Game/part.bin"), big[1000:51000])                                   # one run of a base file: range? (by name: none)
write(os.path.join(T, "readme.txt"), "read me\n")                                          # its name matches Readme.TXT, case aside
write(os.path.join(T, "Game/new.txt"), "a new text file\n")
write(os.path.join(T, "Game/new.bin"), bytes(range(256)) * 50)
write(os.path.join(T, "Game/empty.dat"), b"")
write(os.path.join(T, "Game/deep/er/x.txt"), "deep\n")
os.symlink("game.exe", os.path.join(T, "Game/run"))
os.chmod(os.path.join(T, "Game/game.exe"), 0o4755)
bases = jsonfile("b1.json", [{"cid": "bafybase", "kind": "zip", "path": P("base.zip")}])
r = run("--json", "tree", "make", P("t1.vgtz"), "--target", T, "--bases", bases, "--work", W)
o = ops(P("t1.vgtz"))
expect("same over the zip", o.get("Game/game.exe"), "same")
expect("a patched text file", o.get("Game/config.ini"), "patch")
expect("pieces of a binary", o.get("Game/data/blob.bin"), "pieces")
expect("a file matched by its name, case aside", o.get("readme.txt"), "same")
expect("new text", o.get("Game/new.txt"), "new")
expect("new binary", o.get("Game/new.bin"), "new")
expect("an empty file", o.get("Game/empty.dat"), "new")
expect("a link", o.get("Game/run"), "link")
expect("nested folders", [k for k in o if k.startswith("Game/deep")], ["Game/deep", "Game/deep/er", "Game/deep/er/x.txt"])
lines = {l.split("\t")[1]: l for l in table(P("t1.vgtz"))}
expect("the setuid mode kept as permission bits only", lines.get("Game/game.exe", "").split("\t")[3], "755")
if "pieces" in lines.get("Game/data/blob.bin", "") and "zero 8000" not in lines["Game/data/blob.bin"]:
    FAIL.append("a zero run is a zero piece: " + lines["Game/data/blob.bin"][:200])
with zipfile.ZipFile(P("t1.vgtz")) as z:
    names = z.namelist()
expect("the members", sorted(n for n in names if n != "TREE.txt"),
       sorted(["add/Game/new.txt.add", "add/Game/new.bin.add.zst", "add/Game/part.bin.add.zst",
               "add/Game/deep/er/x.txt.add", "patch/Game/config.ini.patch"]))
h1 = hashlib.sha256(open(P("t1.vgtz"), "rb").read()).hexdigest()
run("--json", "tree", "make", P("t1b.vgtz"), "--target", T, "--bases", bases, "--work", W)
expect("a second run writes the same bytes", hashlib.sha256(open(P("t1b.vgtz"), "rb").read()).hexdigest(), h1)

# ---- 2. a zip target not made on Unix, out of order, with a link and a folder; a zip base given as bytes
zip_store(P("t2.zip"), [("z.txt", "zed\n"), ("A/", None), ("A/game.exe", big), ("A/lnk", ("link", "game.exe"))])
zip_store(P("t2dos.zip"), [("z.txt", "zed\n"), ("A/game.exe", big)], unix=False)
b2 = jsonfile("b2.json", [{"cid": "bafybase", "kind": "zip", "bytes": P("base.zip")}])
run("--json", "tree", "make", P("t2.vgtz"), "--target", P("t2.zip"), "--bases", b2, "--work", W)
o = ops(P("t2.vgtz")); expect("zip target: same by content", o.get("A/game.exe"), "same"); expect("zip target: its link", o.get("A/lnk"), "link")
run("--json", "tree", "make", P("t2d.vgtz"), "--target", P("t2dos.zip"), "--bases", b2, "--work", W)
expect("a zip made elsewhere: no mode", {l.split("\t")[1]: l.split("\t")[3] for l in table(P("t2d.vgtz")) if l.startswith(("same", "new"))}.get("z.txt"), "-")

# ---- 3. a view base over a toy content (folders, a file in two extents); a view base given as {kind: file} content
desc = {"NAME": "two parts", "ISA": 10, "MODE": "VIEW", "NAMES": "ascii", "ENTRY": "@v",
        "CODE": ["@v", "echar 100", "edir", "echar 100", "echar 47", "echar 102", "epart 512 4", "epart 1024 4", "efin",
                 "echar 103", "efinish 2048 6", "end"]}
content = bytearray(4096); content[512:516] = b"ABCD"; content[1024:1028] = b"EFGH"; content[2048:2054] = b"gggggg"
write(P("disc.img"), bytes(content)); write(P("view.json"), json.dumps(desc))
run("view", "ls", P("view.json"), P("disc.img"), "--out", P("disc.vgview"))
T3 = P("t3"); shutil.rmtree(T3, ignore_errors=True)
write(os.path.join(T3, "d/f"), b"ABCDEFGH"); write(os.path.join(T3, "g"), b"gggggg"); write(os.path.join(T3, "h"), b"gggggg-more")
b3 = jsonfile("b3.json", [{"cid": "bafyview", "kind": "view", "path": P("disc.vgview"), "content": {"kind": "file", "path": P("disc.img")}}])
run("--json", "tree", "make", P("t3.vgtz"), "--target", T3, "--bases", b3, "--work", W)
o = ops(P("t3.vgtz")); expect("a file of two extents, whole", o.get("d/f"), "same"); expect("a view file", o.get("g"), "same")
write(P("short.img"), bytes(content[:1000]))
b3s = jsonfile("b3s.json", [{"cid": "bafyview", "kind": "view", "path": P("disc.vgview"), "content": P("short.img")}])
run("--json", "tree", "make", P("t3s.vgtz"), "--target", T3, "--bases", b3s, "--work", W, ok=False)   # a listing past its content

# ---- 4. a delta over one base and over two; a delta that does not read
write(P("one.bin"), big[:150000]); write(P("two.bin"), big[150000:])
write(P("whole.bin"), big[:150000] + b"!" * 100 + big[150000:])
run("vfs", "delta", P("d2.vgdelta"), "--make", "--base", P("one.bin"), "--base", P("two.bin"), "--target", P("whole.bin"))
zip_store(P("tz.zip"), [("whole.bin", big[:150000] + b"!" * 100 + big[150000:]), ("x.txt", "x\n")])
run("vfs", "delta", P("tz.vgdelta"), "--make", "--base", P("base.zip"), "--target", P("tz.zip"))
tb = jsonfile("tb.json", {"kind": "delta", "path": P("tz.vgdelta"), "bases": [P("base.zip")]})
b4 = jsonfile("b4.json", [{"cid": "bafyd", "kind": "file", "bytes": {"kind": "delta", "path": P("d2.vgdelta"), "bases": [P("one.bin"), {"kind": "file", "path": P("two.bin")}]}}])
run("--json", "tree", "make", P("t4.vgtz"), "--target-bytes", tb, "--bases", b4, "--work", W)
o = ops(P("t4.vgtz")); expect("a file over a delta over two bases", o.get("whole.bin"), "same")
write(P("junk.vgdelta"), b"not a delta at all" * 10)
bj = jsonfile("bj.json", [{"cid": "bafyd", "kind": "file", "bytes": {"kind": "delta", "path": P("junk.vgdelta"), "bases": [P("one.bin")]}}])
run("--json", "tree", "make", P("tj.vgtz"), "--target-bytes", tb, "--bases", bj, "--work", W, ok=False)

# ---- 5. a tree base: a chain
b5 = jsonfile("b5.json", [{"cid": "bafyt1", "kind": "tree", "path": P("t1.vgtz"), "bases": [{"cid": "bafybase", "kind": "zip", "path": P("base.zip")}]}])
T5 = P("t5"); shutil.rmtree(T5, ignore_errors=True); shutil.copytree(T, T5, symlinks=True)
os.remove(os.path.join(T5, "Game/new.txt"))
run("--json", "tree", "make", P("t5.vgtz"), "--target", T5, "--bases", b5, "--work", W)
o = ops(P("t5.vgtz")); expect("over its predecessor: the patched file same", o.get("Game/config.ini"), "same")
expect("a deleted file is absent", "Game/new.txt" in o, False)

# ---- 5b. a release that renames its root folder (wine-mono-7.4.0/ then wine-mono-8.1.0/): each file matched with the
# base file of its path below its first folder, the name alone being in two places
lib = bytes((i * 13 + i // 97) & 0xFF for i in range(200000)); gac = bytes((i * 29 + 5) & 0xFF for i in range(200000))
zip_store(P("mono.zip"), [("wine-mono-7.4.0/lib/a.dll", lib), ("wine-mono-7.4.0/gac/a.dll", gac)])
TM = P("tmono"); shutil.rmtree(TM, ignore_errors=True)
write(os.path.join(TM, "wine-mono-8.1.0/lib/a.dll"), lib[:90000] + b"8.1.0 changed this" + lib[90000:])
write(os.path.join(TM, "wine-mono-8.1.0/gac/a.dll"), gac[:150000] + bytes(500) + gac[150000:])
run("--json", "tree", "make", P("tm.vgtz"), "--target", TM, "--bases", jsonfile("bm.json", [{"cid": "bafymono", "kind": "zip", "path": P("mono.zip")}]), "--work", W)
o = ops(P("tm.vgtz"))
expect("a renamed root: lib's file over its own", o.get("wine-mono-8.1.0/lib/a.dll"), "pieces")
expect("a renamed root: the GAC's file over its own", o.get("wine-mono-8.1.0/gac/a.dll"), "pieces")
pl = {l.split("\t")[1]: l for l in table(P("tm.vgtz"))}
expect("a renamed root: matched below the root", "wine-mono-7.4.0/lib/a.dll" in pl.get("wine-mono-8.1.0/lib/a.dll", "") and "gac" not in pl.get("wine-mono-8.1.0/lib/a.dll", ""), True)

# ---- 5c. a coded base (a container made again from its plugin's content and record, as gen 9's disc tracks and
# cabinets are): a deflated zip coded by ZIP, the target holding that zip, found the same file
with zipfile.ZipFile(P("coded.zip"), "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr(zipfile.ZipInfo("a.txt", (1980, 1, 1, 0, 0, 0)), text * 20, zipfile.ZIP_DEFLATED)
    z.writestr(zipfile.ZipInfo("b.bin", (1980, 1, 1, 0, 0, 0)), big[:60000], zipfile.ZIP_DEFLATED)
r = run("--json", "cids", "code", "ZIP", P("coded.zip"), P("coded.content"), P("coded.rec"), "--version", "2")
TC = P("tcoded"); shutil.rmtree(TC, ignore_errors=True); os.makedirs(TC); shutil.copy(P("coded.zip"), os.path.join(TC, "coded.zip"))
cb = jsonfile("bc.json", [{"cid": "bafycoded", "kind": "file", "bytes": {"kind": "coded", "plugin": "ZIP", "version": 2, "record": P("coded.rec"), "content": P("coded.content")}}])
run("--json", "tree", "make", P("tc.vgtz"), "--target", TC, "--bases", cb, "--work", W)
expect("a coded base: its container made again, the same file", ops(P("tc.vgtz")).get("coded.zip"), "same")
cbad = jsonfile("bcbad.json", [{"cid": "bafycoded", "kind": "file", "bytes": {"kind": "coded", "plugin": "ZIP", "version": 2, "record": P("coded.rec"), "content": P("coded.zip")}}])
rb = subprocess.run([a.binary, "--json", "tree", "make", P("tcbad.vgtz"), "--target", TC, "--bases", cbad, "--work", W], capture_output=True, text=True, cwd=W)
if rb.returncode == 0: expect("a record over other content: never the same file", ops(P("tcbad.vgtz")).get("coded.zip") != "same", True)

# ---- 5d. tree pieces: ONE file (a disc image) as runs of its bases' files and new bytes. Its members, listed by the
# ISO 9660 plugin, found whole in the bases: DATA1.CAB and DATA1.HDR one run each, the rest new; one changed byte in a
# base and that member is new instead (skipped without genisoimage)
if shutil.which("genisoimage"):
    import random
    rnd = random.Random(7)
    cab = bytes(rnd.getrandbits(8) for _ in range(600000)); hdr = bytes(rnd.getrandbits(8) for _ in range(40000))
    for n, d in (("DATA1.CAB", cab), ("DATA1.HDR", hdr), ("SETUP.INI", "[Startup]\nAppName=Test\n" * 50)): write(P("isotree", n), d)
    subprocess.run(["genisoimage", "-quiet", "-o", P("gold.iso"), "-J", "-r", P("isotree")], check=True)
    zip_store(P("isobases.zip"), [("DATA1.CAB", cab), ("DATA1.HDR", hdr)])
    bi = jsonfile("bi.json", [{"cid": "bafyisob", "kind": "zip", "path": P("isobases.zip")}])
    r = run("--json", "tree", "pieces", P("gold.plan.json"), "--target", P("gold.iso"), "--bases", bi)
    pl = json.load(open(P("gold.plan.json"))) if os.path.exists(P("gold.plan.json")) else {}
    expect("tree pieces: both base files found whole", pl.get("matched"), 2)
    expect("tree pieces: their bytes from the bases", pl.get("bytes_from_bases"), len(cab) + len(hdr))
    expect("tree pieces: a run of each base file, whole", sorted(p[2] - p[1] for p in pl.get("pieces", []) if p[0] not in ("new", "zero")), [len(hdr), len(cab)])
    expect("tree pieces: the plan's size is the image's", pl.get("size"), os.path.getsize(P("gold.iso")))
    zip_store(P("isobases2.zip"), [("DATA1.CAB", cab[:1000] + b"X" + cab[1001:]), ("DATA1.HDR", hdr)])
    run("--json", "tree", "pieces", P("gold2.plan.json"), "--target", P("gold.iso"), "--bases", jsonfile("bi2.json", [{"cid": "bafyisob", "kind": "zip", "path": P("isobases2.zip")}]))
    pl2 = json.load(open(P("gold2.plan.json"))) if os.path.exists(P("gold2.plan.json")) else {}
    expect("tree pieces: a base file one byte off is no match", pl2.get("matched"), 1)
    addz = subprocess.run(["zstd", "-dc", pl2.get("add", "")], capture_output=True).stdout if pl2.get("add") else b""
    iso = open(P("gold.iso"), "rb").read(); out = bytearray(); at = 0; srcs = {}
    for pc in pl2.get("pieces", []):
        if pc[0] == "new": out += addz[at:at + pc[1]]; at += pc[1]
        elif pc[0] == "zero": out += bytes(pc[1])
        else: out += hdr[pc[1]:pc[2]]                                  # (the one base file it keeps: DATA1.HDR)
    expect("tree pieces: the plan and its .add.zst rebuild the image, checked here", hashlib.sha256(bytes(out)).hexdigest(), hashlib.sha256(iso).hexdigest())
    shutil.rmtree(P("pwork"), ignore_errors=True); os.makedirs(P("pwork"))
    run("--json", "tree", "pieces", P("gold3.plan.json"), "--target", P("gold.iso"), "--bases", bi, "--work", P("pwork"))
    expect("tree pieces --work: the same plan, and nothing left in it", (json.load(open(P("gold3.plan.json"))).get("pieces") if os.path.exists(P("gold3.plan.json")) else None, os.listdir(P("pwork"))), (pl.get("pieces"), []))
    run("--json", "tree", "pieces", P("x.plan.json"), "--bases", bi, ok=False)                     # no target

# ---- 5e. every file goes through the streaming matcher (there was an in-memory one for files up to 512 MiB; the
# variable that lowered its limit is now ignored): a changed bulk file over its base at the same path is pieces, not
# new. Twice: the target a mapped zip member (flat where it lies), and the target bytes a delta's rebuild (spilled once
# to the work folder)
bigb = bytes((i * 31 + i // 4093) & 0xFF for i in range(3_000_000))
bigt = bigb[:1_000_000] + bytes(range(256)) * 40 + bigb[1_010_240:]
zip_store(P("bigbase.zip"), [("Content/bulk.blk", bigb)])
zip_store(P("bigtarget.zip"), [("Content/bulk.blk", bigt)])
bb = jsonfile("bbig.json", [{"cid": "bafybig", "kind": "zip", "path": P("bigbase.zip")}])
env = dict(os.environ, VIDYAGOD_TREE_BIG_MIB="1")
def runenv(*args, ok=True):
    r = subprocess.run([a.binary, *args], capture_output=True, text=True, cwd=W, env=env)
    if ok and r.returncode != 0: FAIL.append(f"{' '.join(args[:3])}: exit {r.returncode}: {(r.stderr or r.stdout).strip()[-300:]}")
    return r
runenv("--json", "tree", "make", P("tbig.vgtz"), "--target", P("bigtarget.zip"), "--bases", bb, "--work", W)
expect("a bulk file over the limit, mapped: pieces over its base", ops(P("tbig.vgtz")).get("Content/bulk.blk"), "pieces")
runenv("vfs", "delta", P("big.vgdelta"), "--make", "--base", P("bigbase.zip"), "--target", P("bigtarget.zip"))
tbj = jsonfile("tbig.json", {"kind": "delta", "path": P("big.vgdelta"), "bases": [P("bigbase.zip")]})
runenv("--json", "tree", "make", P("tbig2.vgtz"), "--target-bytes", tbj, "--bases", bb, "--work", W)
expect("a bulk file over the limit, a delta's rebuild: pieces over its base", ops(P("tbig2.vgtz")).get("Content/bulk.blk"), "pieces")
expect("the spill is gone", [n for n in os.listdir(W) if n.startswith((".spill-", ".tree-", "vgdelta_"))], [])

# ---- 5f. tree similar: which old files a new file's bytes came from, whatever the names (Minecraft's obfuscated
# classes renamed between versions; a file split, renamed, merged): a renamed, edited file maps to its old file; a
# file merged from two maps to both, the bigger part first; a renamed but identical file is "same"; a new file to none
import random as _r
_g = _r.Random(11)
ca = bytes(_g.getrandbits(8) for _ in range(120000)); cb = bytes(_g.getrandbits(8) for _ in range(90000)); cc = bytes(_g.getrandbits(8) for _ in range(50000))
zip_store(P("simbase.zip"), [("a/Foo.class", ca), ("b/Bar.class", cb), ("c/Same.class", cc)])
zip_store(P("simtarget.zip"), [
    ("x/q.class", ca[:60000] + b"edited" * 50 + ca[60300:]),        # Foo, renamed and edited
    ("y/m.class", cb[10000:80000] + ca[20000:50000]),                # merged: most of Bar, then part of Foo
    ("z/r.class", cc),                                              # Same, renamed only
    ("n/new.class", bytes(_g.getrandbits(8) for _ in range(40000))), # new
])
run("--json", "tree", "similar", P("sim.plan.json"), "--target", P("simtarget.zip"), "--bases", jsonfile("bsim.json", [{"cid": "bafysim", "kind": "zip", "path": P("simbase.zip")}]))
sp = json.load(open(P("sim.plan.json"))) if os.path.exists(P("sim.plan.json")) else {}
bypath = {f["path"]: [b["base"].split("/", 1)[1] for b in f["bases"]] for f in sp.get("files", [])}
expect("tree similar: a renamed, edited file over its old file", bypath.get("x/q.class"), ["a/Foo.class"])
expect("tree similar: a file merged from two over both, the bigger part first", bypath.get("y/m.class"), ["b/Bar.class", "a/Foo.class"])
expect("tree similar: a renamed identical file is the same", (sp.get("same"), "z/r.class" in bypath), (1, False))
expect("tree similar: a new file over nothing", (sp.get("no_base"), "n/new.class" in bypath), (1, False))

# ---- 5f2. tree similar's chunk cache: a second run reads each base file's chunks from it and plans the same; a cache
# file that does not add up to its base file is cut again; an empty --paths reads no base file at all
simb = jsonfile("bsim2.json", [{"cid": "bafysim", "kind": "zip", "path": P("simbase.zip")}])
run("--json", "tree", "similar", P("simc1.plan.json"), "--target", P("simtarget.zip"), "--bases", simb, "--chunk-cache", P("simcc"))
cfiles = sorted(os.listdir(P("simcc"))) if os.path.isdir(P("simcc")) else []
expect("tree similar --chunk-cache: one chunk list per base file", (len(cfiles), all(f.endswith(".chunks") for f in cfiles)), (3, True))
plan1 = json.load(open(P("simc1.plan.json"))).get("files") if os.path.exists(P("simc1.plan.json")) else None
expect("tree similar --chunk-cache: the plan is the one without a cache", plan1, sp.get("files"))
for f in cfiles:                                        # (each list's chunks made to say they are someone else's)
    raw = bytearray(open(P("simcc", f), "rb").read()); raw[:8] = bytes(8); open(P("simcc", f), "wb").write(bytes(raw))
run("--json", "tree", "similar", P("simc2.plan.json"), "--target", P("simtarget.zip"), "--bases", simb, "--chunk-cache", P("simcc"))
plan2 = json.load(open(P("simc2.plan.json"))).get("files") if os.path.exists(P("simc2.plan.json")) else None
expect("tree similar --chunk-cache: the chunks are READ from the cache (a cached first chunk changed changes the plan)", plan2 != plan1, True)
for f in cfiles: open(P("simcc", f), "ab").write(bytes(12))   # (now they add up to more than their file: cut again)
run("--json", "tree", "similar", P("simc3.plan.json"), "--target", P("simtarget.zip"), "--bases", simb, "--chunk-cache", P("simcc"))
plan3 = json.load(open(P("simc3.plan.json"))).get("files") if os.path.exists(P("simc3.plan.json")) else None
expect("tree similar --chunk-cache: a list that does not add up to its file is cut again", plan3, plan1)
run("--json", "tree", "similar", P("simc4.plan.json"), "--target", P("simtarget.zip"), "--bases", simb, "--chunk-cache", P("simcc4"), "--paths", jsonfile("nopaths.json", []))
p4 = json.load(open(P("simc4.plan.json"))) if os.path.exists(P("simc4.plan.json")) else {}
expect("tree similar --paths []: no target, and no base file read", (p4.get("targets"), os.listdir(P("simcc4")) if os.path.isdir(P("simcc4")) else []), (0, []))

# ---- 5f3. padding is not shared content: a long run of one byte value is cut into identical chunks, so any two padded
# files seemed to share them (BioShock 2's Steam.dll came out zpatched over a 1.4 GB texture pack). A target file of
# padding and fresh bytes gets no base, though a base file holds the same padding (zeros and 0xFF) among other content;
# that base file itself, renamed, is still the same. Twice: cutting the bases, then reading their chunks from the cache
_p = _r.Random(41)
pad0, padff = bytes(200_000), b"\xff" * 100_000
pbase = _p.randbytes(150_000) + pad0 + _p.randbytes(80_000) + padff
zip_store(P("padbase.zip"), [("tex/pack.blk", pbase)])
zip_store(P("padtarget.zip"), [("bin/steam.dll", _p.randbytes(40_000) + pad0 + _p.randbytes(30_000) + padff), ("bin/copy.blk", pbase)])
pbj = jsonfile("padbase.json", [{"cid": "bafypad", "kind": "zip", "path": P("padbase.zip")}])
shutil.rmtree(P("padcc"), ignore_errors=True)
for n in ("1", "2"):
    run("--json", "tree", "similar", P("pad" + n + ".plan.json"), "--target", P("padtarget.zip"), "--bases", pbj, "--chunk-cache", P("padcc"))
    pp = json.load(open(P("pad" + n + ".plan.json"))) if os.path.exists(P("pad" + n + ".plan.json")) else {}
    expect("tree similar: a file of padding and fresh bytes gets no base for its padding (run " + n + ")", ([f["path"] for f in pp.get("files", [])], pp.get("no_base")), ([], 1))
    expect("tree similar: a padded base file, renamed, is still the same (run " + n + ")", pp.get("same"), 1)

# ---- 5f3. inputs on the SSD (or tmp) keep the threads asked for: only a file on a spinning disk drops a run to one
# thread (checked by hand on the library disk; a test machine has no disk to spin)
_rt = run("--json", "tree", "similar", P("simt.plan.json"), "--target", P("simtarget.zip"), "--bases", simb, "--threads", "8")
try: _tj = json.loads(_rt.stdout)
except Exception: _tj = {}
expect("tree similar --threads 8 on files that do not spin: 8 threads", _tj.get("threads"), 8)

# ---- 5f4. an archive packed from many old files (DOOM's extras.wad: 44 of the old release's soundtrack files inside 625
# MB of new bytes): with --pieces the cover goes past --max to every old file it holds, and pieces are kept though under a
# tenth of it comes from them; --target-bytes reads the target as bytes JSON
_m = _r.Random(31)
olds = [(f"music/T{i:02d}.ogg", _m.randbytes(150000 + 1000 * i)) for i in range(12)]
zip_store(P("manybase.zip"), olds)
packed = b"".join(_m.randbytes(400000) + d for _, d in olds) + _m.randbytes(20000000)
zip_store(P("manytarget.zip"), [("extras.wad", packed)])
mb = jsonfile("bmany.json", [{"cid": "bafymany", "kind": "zip", "path": P("manybase.zip")}])
run("--json", "tree", "similar", P("many.plan.json"), "--target-bytes", jsonfile("manyt.json", {"kind": "file", "path": P("manytarget.zip")}),
    "--bases", mb, "--pieces", P("many.adds"), "--threads", "4")
mp = json.load(open(P("many.plan.json"))) if os.path.exists(P("many.plan.json")) else {}
mf = (mp.get("files") or [{}])[0]
expect("tree similar --pieces: an archive of 12 old files gets pieces over all 12 (--max is the zpatch's 4)",
       (len(mf.get("bases", [])), mf.get("pieces_bases"), "cid" in mf), (4, 12, True))
olds_total = sum(len(d) for _, d in olds)
expect("tree similar --pieces: kept though under a tenth comes from old files, every old file's bytes from its base",
       (olds_total * 10 < len(packed), mf.get("bytes_from_bases", 0) >= olds_total - 12 * 4096), (True, True))
madd = subprocess.run(["zstd", "-dc", mf["add"]], capture_output=True).stdout if mf.get("add") else b""
bycid = {}
for b in mf.get("bases", []): bycid[b["cid"]] = dict(olds)[b["base"].split("/", 1)[1]]
out = bytearray(); at = 0; unknown = set()
for pc in mf.get("pieces", []):
    if pc[0] == "new": out += madd[at:at + pc[1]]; at += pc[1]
    elif pc[0] == "zero": out += bytes(pc[1])
    elif pc[0] in bycid: out += bycid[pc[0]][pc[1]:pc[2]]
    else: unknown.add(pc[0]); out += bytes(pc[2] - pc[1])
# (pieces name old files past --max by CID too: those are checked by the binary's own rebuild; here, the 4 listed ones)
expect("tree similar --pieces: the pieces name more old files than the zpatch's 4", len(unknown) >= 8, True)
expect("tree similar --pieces: the archive's size from its pieces", len(out), len(packed))

# ---- 5g. tree similar --pieces: a file over 64 MiB (still zpatchable: 2 GiB is the limit, file and bases) made of parts of two old files and new
# bytes (the tail of one running straight into the head of the other) is skipped without --pieces, listed with it (not zpatchable), and its pieces over the bases (each run of ONE base,
# split where the joined bases meet) with its new bytes rebuild it exactly, checked here independently of the binary
_h = _r.Random(23)
ba = _h.randbytes(50 << 20); bb = _h.randbytes(40 << 20); fresh = _h.randbytes(1 << 20)
zip_store(P("bigbase.zip"), [("old/A.pak", ba), ("old/B.pak", bb)])
os.makedirs(P("bigtarget/new"), exist_ok=True)
bigt = ba[10 << 20:] + bb[:24 << 20] + fresh + bytes(1 << 20)     # (A's tail runs straight into B's head: one copy run
                                                                   # of the joined bases crosses from A into B)
write(P("bigtarget/new/joined.pak"), bigt)
bbj = jsonfile("bbig.json", [{"cid": "bafybig", "kind": "zip", "path": P("bigbase.zip")}])
run("--json", "tree", "similar", P("big0.plan.json"), "--target", P("bigtarget"), "--bases", bbj)
b0 = json.load(open(P("big0.plan.json"))) if os.path.exists(P("big0.plan.json")) else {}
expect("tree similar: a file over 64 MiB is left out without --pieces", (b0.get("over_64_mib"), len(b0.get("files", []))), (1, 0))
run("--json", "tree", "similar", P("big.plan.json"), "--target", P("bigtarget"), "--bases", bbj, "--pieces", P("big.adds"))
bp = json.load(open(P("big.plan.json"))) if os.path.exists(P("big.plan.json")) else {}
bf = (bp.get("files") or [{}])[0]
expect("tree similar --pieces: the big file over both old files, the bigger part first, zpatchable (under 2 GiB)",
       ([b["base"].split("/", 1)[1] for b in bf.get("bases", [])], bf.get("zpatch")), (["old/A.pak", "old/B.pak"], True))
src = {b["cid"]: {"old/A.pak": ba, "old/B.pak": bb}[b["base"].split("/", 1)[1]] for b in bf.get("bases", [])}
addb = subprocess.run(["zstd", "-dc", bf["add"]], capture_output=True).stdout if bf.get("add") else b""
out = bytearray(); at = 0
for pc in bf.get("pieces", []):
    if pc[0] == "new": out += addb[at:at + pc[1]]; at += pc[1]
    elif pc[0] == "zero": out += bytes(pc[1])
    else: expect("tree similar --pieces: a piece stays inside its base", pc[2] <= len(src.get(pc[0], b"")), True); out += src.get(pc[0], b"")[pc[1]:pc[2]]
expect("tree similar --pieces: the pieces rebuild the file", (len(out), hashlib.sha256(bytes(out)).hexdigest()), (len(bigt), hashlib.sha256(bigt).hexdigest()))
expect("tree similar --pieces: every new byte read, and only those", at, len(addb))
expect("tree similar --pieces: most of it from the bases, the fresh MiB new", (bf.get("bytes_from_bases", 0) >= len(bigt) - (3 << 20), (1 << 20) <= bf.get("bytes_new", 0) < (2 << 20)), (True, True))
expect("tree similar --pieces: the zeros held as zeros", any(pc[0] == "zero" and pc[1] >= (1 << 20) - 65536 for pc in bf.get("pieces", [])), True)

# ---- 5h. --threads: tree make and tree similar --pieces write the same bytes with one thread and with eight, over
# dozens of files (same, edited in place, grown with zeros, renamed and edited, new bytes at an old path, edited text,
# new files); tree similar with --work leaves nothing behind in it, nor in the plan's folder without one
_t = _r.Random(31)
mbase, mtarget = [], {}
for i in range(54):
    d = _t.randbytes(_t.randint(150_000, 600_000)); n = f"pak/f{i:02d}.bin"
    mbase.append((n, d)); k = i % 6
    if k == 0: mtarget[n] = d
    elif k == 1: c = len(d) // 2; mtarget[n] = d[:c] + _t.randbytes(3000) + d[c + 2000:]
    elif k == 2: mtarget[f"moved/g{i:02d}.dat"] = d[1000:] + _t.randbytes(500)
    elif k == 3: mtarget[n] = _t.randbytes(len(d) // 3)
    elif k == 4: mtarget[n] = d + bytes(70000) + d[:50000]
    else: mtarget[n] = d[: len(d) // 2] + mbase[i - 1][1][: len(mbase[i - 1][1]) // 2]
for i in range(12):
    t = "".join(f"setting{j}={_t.randint(0, 10**9)}\n" for j in range(400)); n = f"cfg/c{i:02d}.ini"
    mbase.append((n, t.encode())); mtarget[n] = t.replace(f"setting{i}=", "setting_changed=").encode()
    mtarget[f"new/n{i:02d}.bin"] = _t.randbytes(_t.randint(1000, 200_000))
zip_store(P("mbase.zip"), mbase)
MT = P("mtarget"); shutil.rmtree(MT, ignore_errors=True)
for n, d in mtarget.items(): write(os.path.join(MT, n), d)
mbj = jsonfile("mbase.json", [{"cid": "bafymany", "kind": "zip", "path": P("mbase.zip")}])
def tree_bytes(threads):
    shutil.rmtree(P("mwork" + threads), ignore_errors=True); os.makedirs(P("mwork" + threads))
    run("--json", "tree", "make", P("m" + threads + ".vgtz"), "--target", MT, "--bases", mbj, "--work", P("mwork" + threads), "--threads", threads)
    return open(P("m" + threads + ".vgtz"), "rb").read() if os.path.exists(P("m" + threads + ".vgtz")) else b""
m1, m8 = tree_bytes("1"), tree_bytes("8")
mo = ops(P("m1.vgtz"))
expect("--threads fixture: every kind of file", sorted(set(mo.values())), ["dir", "new", "patch", "pieces", "same"])
expect("tree make --threads 8: the same tree as --threads 1, byte for byte", (len(m8), hashlib.sha256(m8).hexdigest()), (len(m1), hashlib.sha256(m1).hexdigest()))
expect("tree make --threads: nothing left in the work folder", (os.listdir(P("mwork1")), os.listdir(P("mwork8"))), ([], []))
def similar_bytes(threads, work=True):
    shutil.rmtree(P("madds"), ignore_errors=True); shutil.rmtree(P("mswork"), ignore_errors=True); os.makedirs(P("mswork"))
    run("--json", "tree", "similar", P("ms.plan.json"), "--target", MT, "--bases", mbj, "--pieces", P("madds"), "--threads", threads, *(["--work", P("mswork")] if work else []))
    plan = open(P("ms.plan.json"), "rb").read() if os.path.exists(P("ms.plan.json")) else b""
    adds = {}
    for root, _, fs in os.walk(P("madds")):
        for f in fs: adds[os.path.relpath(os.path.join(root, f), P("madds"))] = hashlib.sha256(open(os.path.join(root, f), "rb").read()).hexdigest()
    return plan, adds, sorted(os.listdir(P("mswork")))
s1, s8, s0 = similar_bytes("1"), similar_bytes("8"), similar_bytes("8", work=False)
msp = json.loads(s1[0] or b"{}")
expect("--threads fixture: tree similar lists files with pieces and with new bytes", (msp.get("with_pieces", 0) >= 20, len(s1[1]) >= 10), (True, True))
expect("tree similar --threads 8: the same plan as --threads 1, byte for byte", hashlib.sha256(s8[0]).hexdigest(), hashlib.sha256(s1[0]).hexdigest())
expect("tree similar --threads 8: the same .add.zst files, byte for byte", s8[1], s1[1])
expect("tree similar --threads 8 with the plan's folder as work: the same plan", hashlib.sha256(s0[0]).hexdigest(), hashlib.sha256(s1[0]).hexdigest())
expect("tree similar --work: nothing left in it", (s1[2], s8[2]), ([], []))
expect("tree similar and tree pieces without --work: nothing left in the plan's folder", [n for n in os.listdir(W) if n.startswith((".similar-", ".spill-", ".pieces-", ".tree-", "vgdelta_"))], [])

# ---- 6. refusals
jsonfile("notlist.json", {"kind": "zip"})
run("--json", "tree", "make", P("x.vgtz"), "--target", T, "--bases", P("notlist.json"), "--work", W, ok=False)
T6 = P("t6"); shutil.rmtree(T6, ignore_errors=True); os.makedirs(T6)
os.symlink("/etc/passwd", os.path.join(T6, "abs"))
run("--json", "tree", "make", P("x.vgtz"), "--target", T6, "--bases", bases, "--work", W, ok=False)    # a link leaving the tree
zip_store(P("tlong.zip"), [("long", ("link", "x" * 5000))])
run("--json", "tree", "make", P("x.vgtz"), "--target", P("tlong.zip"), "--bases", bases, "--work", W, ok=False)   # a link over 4096 bytes
zip_store(P("tdef.zip"), [("a.txt", ("deflate", b"a" * 1000))])
run("--json", "tree", "make", P("x.vgtz"), "--target", P("tdef.zip"), "--bases", bases, "--work", W, ok=False)   # a compressed target
with zipfile.ZipFile(P("tdup.zip"), "w") as z:
    z.writestr("a.txt", "1"); z.writestr("b.txt", "2")
raw = open(P("tdup.zip"), "rb").read().replace(b"b.txt", b"a.txt"); write(P("tdup.zip"), raw)
run("--json", "tree", "make", P("x.vgtz"), "--target", P("tdup.zip"), "--bases", bases, "--work", W, ok=False)   # a path twice
jsonfile("badkind.json", [{"cid": "bafyx", "kind": "rar", "path": P("base.zip")}])
run("--json", "tree", "make", P("x.vgtz"), "--target", T, "--bases", P("badkind.json"), "--work", W, ok=False)
for n in ("x.vgtz", "x.vgtz.making"):
    if os.path.exists(P(n)): FAIL.append("a refused run left " + n)

if not a.keep: shutil.rmtree(W, ignore_errors=True)
if FAIL:
    print("tree_make_check: FAILED"); [print("  " + f) for f in FAIL]; sys.exit(1)
print("tree_make_check: OK (17 groups)")
