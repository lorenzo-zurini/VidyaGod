#!/usr/bin/env python3
"""Builds the launch-matrix fixture: a synthetic library exercising every launch-engine feature.

The point is COVERAGE, not realism. Every node type, every mode of every type, and the combinations that have
actually broken before (a delta over the zip beneath it, a WHEN that reads inert and fires anyway, a runner chain
two hops long, a graft on a graft) exist here so that touching the launch engine has something to fail against.

Everything is generated, deterministically, from this file: content zips are STORE (the format's own
requirement), file mtimes are pinned, and no bytes are committed to the repo. Run it, resolve the launchables,
diff against tests/fixtures/launchmatrix/golden/.

ADDING A FEATURE: add it to the matrix here, re-run the harness with --update, and commit the golden diff. The
diff IS the review — it shows exactly what the new feature changed about every plan it touches.
"""
import base64, hashlib, json, os, shutil, stat, sys, zipfile

FIXED_DATE = (2020, 1, 1, 0, 0, 0)     # pinned so a regenerated zip is byte-identical

def store_zip(path, entries):
    """A STORE (uncompressed) zip — the format refuses DEFLATE in mountable content."""
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as Z:
        for name, data in sorted(entries.items()):
            zi = zipfile.ZipInfo(name, date_time=FIXED_DATE)
            zi.external_attr = 0o644 << 16
            Z.writestr(zi, data)

def write(path, data, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as F:
        F.write(data if isinstance(data, bytes) else data.encode())
    os.chmod(path, mode)


# The synthetic "game": it reports what the launch engine actually handed it, in a fixed order, so its stdout
# can be a golden. Everything it prints is a claim about the ENGINE — the composed mount, the edits that were
# applied, the bytes that were patched — not about itself.
PROBE = r"""#!/bin/sh
set -u
echo "=== argv"
i=0; for a in "$@"; do echo "  [$i] $a"; i=$((i+1)); done
echo "=== cwd"
echo "  $(pwd)"
echo "=== env (matrix only)"
env | grep -E '^LM_' | sort | sed 's/^/  /' || true
echo "=== mounted tree"
find . -not -path '*/.*' | LC_ALL=C sort | sed 's/^/  /'
echo "=== layer order (a path contributed by two zips resolves to the upper one)"
echo "  shared.txt: $(cat game/shared.txt 2>/dev/null || echo MISSING)"
echo "  added.txt:  $(cat game/added.txt  2>/dev/null || echo MISSING)"
echo "=== FileEdit results"
echo "  --- config.ini"; sed 's/^/    /' game/config.ini 2>/dev/null || echo "    MISSING"
echo "  --- written.txt"; sed 's/^/    /' game/written.txt 2>/dev/null || echo "    MISSING"
echo "  --- conditional.txt (WHEN %lm_flag% == 1)"; sed 's/^/    /' game/conditional.txt 2>/dev/null || echo "    MISSING"
echo "=== BinaryPatch result (.text, where Replace/Poke landed)"
od -An -tx1 -j 1024 -N40 game/patch.exe 2>/dev/null | tr -s ' ' | sed 's/^ */  /' || echo "  MISSING"
echo "  cave region: $(od -An -tx1 -j 1088 -N8 game/patch.exe 2>/dev/null | tr -s ' ')"
echo "  media/disc.img at 0x8924 (a Poke on a disc image): $(od -An -tx1 -j 35108 -N3 game/media/disc.img 2>/dev/null | tr -s ' ')"
echo "=== delta reconstruction"
echo "  chain/added.txt:     $(cat deltatarget/chain/added.txt 2>/dev/null || echo MISSING)"
echo "  deltatarget/masked.txt (beneath the delta, not its base: shows through): $(cat deltatarget/masked.txt 2>/dev/null || echo MASKED)"
echo "  multi/game/track01.wav (from the second base): $(head -c 22 multi/game/track01.wav 2>/dev/null || echo MISSING) ($(wc -c < multi/game/track01.wav 2>/dev/null || echo 0) bytes)"
echo "  multi/music/track01.wav (a base, hidden under its delta): $(head -c 22 multi/music/track01.wav 2>/dev/null || echo MASKED)"
echo "  depot/main/data.pak (another depot beneath the language chain): $(cat depot/main/data.pak 2>/dev/null || echo MASKED)"
echo "  depot/Localization/english.pak (the language depot, newer build): $(cat depot/Localization/english.pak 2>/dev/null | tail -n 1 || echo MISSING)"
echo "  depot/Localization/old.pak (dropped by the newer build): $(cat depot/Localization/old.pak 2>/dev/null || echo ABSENT)"
echo "=== a file taken out of an archive"
echo "  unpacked/relocated.txt: $(cat unpacked/relocated.txt 2>/dev/null || echo MISSING)"
echo "  carrier/nested/ignored.txt (must be absent): $(cat carrier/nested/ignored.txt 2>/dev/null || echo ABSENT)"
echo "=== take (a library, contained selectively and placed at libs/)"
echo "  libs/kept.dll:    $(cat libs/kept.dll 2>/dev/null || echo MISSING)"
echo "  libs/readme.txt:  $(cat libs/readme.txt 2>/dev/null || echo MISSING)"
echo "  libs/renamed.txt: $(cat libs/renamed.txt 2>/dev/null || echo MISSING)"
echo "  drop.dll / keep.dll / libfile.txt (must be absent): $(ls libs/bin libs/drop.dll libs/keep.dll libs/libfile.txt 2>/dev/null || echo ABSENT)"
echo "  shared/diamond.txt: $(cat shared/diamond.txt 2>/dev/null || echo MISSING)"
echo "=== anchors (a file placed at %Documents% lands where the runner lays its drive out)"
echo "  Documents/lm/single.txt: $(cat ../users/player/Documents/lm/single.txt 2>/dev/null || echo MISSING)"
echo "=== writability (a KEEP dir must be writable, and survive)"
mkdir -p game/saves 2>/dev/null && echo "written by the probe" > game/saves/save.txt 2>/dev/null \
  && echo "  game/saves: writable" || echo "  game/saves: NOT writable"
echo "=== home (the program gets a private one; the user's is read-only)"
REAL=$(getent passwd "$(id -u)" | cut -d: -f6)
case "${HOME-}" in "$REAL"|"") echo "  HOME: the user's (LEAK)" ;; */HOME) echo "  HOME: private" ;; *) echo "  HOME: elsewhere" ;; esac
[ "${XDG_CONFIG_HOME-}" = "${HOME-}/.config" ] && [ "${XDG_STATE_HOME-}" = "${HOME-}/.local/state" ] \
  && [ "${XDG_CACHE_HOME-}" = "${HOME-}/.cache" ] && echo "  XDG config/state/cache: in it" || echo "  XDG config/state/cache: NOT in it"
case "${XDG_DATA_HOME-}" in */lm-xdg-data) echo "  XDG_DATA_HOME: the package's (its ENV wins)" ;; *) echo "  XDG_DATA_HOME: NOT the package's" ;; esac
mkdir -p "${XDG_CONFIG_HOME:-/nonexistent}/lm" 2>/dev/null && echo "  private config: writable" || echo "  private config: NOT writable"
: > "${HOME:-/nonexistent}/lm-unkept-save.dat" 2>/dev/null   # nothing KEEPs it: the launcher must say so at teardown
if touch "$REAL/.vg-launch-matrix-probe" 2>/dev/null; then rm -f "$REAL/.vg-launch-matrix-probe"; echo "  the user's home: WRITABLE (LEAK)"
else echo "  the user's home: read-only"; fi
echo "=== done"
"""

# The removals' probe (lm_removals): what each removal case shows, a file at a time, then the cases' whole tree.
RM_PROBE = r"""#!/bin/sh
set -u
echo "=== argv"
i=0; for a in "$@"; do echo "  [$i] $a"; i=$((i+1)); done
echo "=== removals, each made in its turn"
for f in rm1/a.txt rm1/b.txt rm1/x.txt rm2/keep.txt rm2/Data/old.txt rm2/Data/new.txt rm3/tool.txt rm3/gone.txt rm4/saves/old.sav rm4/saves/slot1.sav; do
  echo "  $f: $(cat "$f" 2>/dev/null || echo ABSENT)"
done
echo "=== their tree"
find rm1 rm2 rm3 rm4 2>/dev/null | LC_ALL=C sort | sed 's/^/  /'
echo "=== done"
"""

# ---------------------------------------------------------------------------------------------------------
# content
# ---------------------------------------------------------------------------------------------------------


def minimal_pe():
    """A hand-built, minimal PE32 — BinaryPatch refuses anything that is not a PE image.

    Built here rather than compiled so the fixture needs no cross-toolchain and is byte-identical everywhere.
    One .text section at RVA 0x1000 over ImageBase 0x400000: the first 64 bytes are a known ramp (00..3f) for
    Replace/Poke to hit with an EXPECT guard, and the rest is zero — the slack a Cave with CAVE "auto" has to
    find for itself.
    """
    import struct
    IMAGE_BASE, SEC_RVA, RAW_PTR, RAW_SIZE = 0x400000, 0x1000, 0x400, 0x400
    pe_off = 0x80
    dos = bytearray(pe_off)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, pe_off)

    coff = struct.pack("<4sHHIIIHH", b"PE\0\0", 0x014C, 1, 0, 0, 0, 0xE0, 0x0102)
    opt = bytearray(0xE0)
    struct.pack_into("<H", opt, 0, 0x10B)                       # PE32
    struct.pack_into("<I", opt, 16, SEC_RVA)                    # AddressOfEntryPoint
    struct.pack_into("<I", opt, 28, IMAGE_BASE)                 # ImageBase (PE32 reads it here)
    struct.pack_into("<I", opt, 32, 0x1000)                     # SectionAlignment
    struct.pack_into("<I", opt, 36, 0x200)                      # FileAlignment
    struct.pack_into("<I", opt, 56, SEC_RVA + RAW_SIZE)         # SizeOfImage
    struct.pack_into("<I", opt, 60, RAW_PTR)                    # SizeOfHeaders

    sec = struct.pack("<8sIIIIIIHHI", b".text\0\0\0", RAW_SIZE, SEC_RVA, RAW_SIZE, RAW_PTR,
                      0, 0, 0, 0, 0x60000020)                   # code | execute | read
    head = bytes(dos) + coff + bytes(opt) + sec
    assert len(head) <= RAW_PTR, len(head)
    body = bytearray(RAW_SIZE)
    body[0:64] = bytes(range(64))                               # the ramp Replace/Poke target
    return head + bytes(RAW_PTR - len(head)) + bytes(body)

def make_content(B):
    # A base zip and a patch zip that OVERLAPS it: layer order is the thing under test, so one path must be
    # contributed by both.
    store_zip(f"{B}/base.zip", {
        "game/data.txt":      "base\n",
        "game/shared.txt":    "from-base\n",
        "game/deep/leaf.txt": "leaf\n",
        "game/config.ini":    "[General]\nSetting=0\nFromVar=unset\nKeep=me\n",
        "game/patch.exe":     minimal_pe(),
    })
    store_zip(f"{B}/patch.zip", {"game/shared.txt": "from-patch\n", "game/added.txt": "added\n"})
    # A TAKE pair relocates ONE FILE out of an archive to a path of its own — it does not mount a nested
    # archive — and only what is taken appears: the rest of the archive is never visible.
    store_zip(f"{B}/carrier.zip", {"nested/relocated.txt": "relocated by a TAKE\n",
                                   "nested/ignored.txt":   "not taken, so never visible\n"})
    # FORM dir and FORM file.
    write(f"{B}/loosedir/note.txt", "loose-dir\n")
    # Mounted UNDER the delta at the same target, to prove the delta is OPAQUE. A base zip cannot show this:
    # it is folded into the delta chain as a byte input and never becomes a layer at all, so opacity has
    # nothing to mask. A dir layer is not a byte view, is not folded, and must therefore disappear.
    write(f"{B}/maskeddir/masked.txt", "beneath a delta that is not built over it: shows through\n")
    write(f"{B}/single.txt", "single-file\n")
    # A disc image placed whole (a FILE layer) and patched by one byte: the mount serves the byte as it reads the file,
    # nothing is copied (the launcher's patch summary says so in the runtime golden).
    disc = bytearray(b"\x11" * 65536)
    disc[0x8924] = 0x05
    write(f"{B}/disc.img", bytes(disc))
    # Grafts (see the node matrix): what a mod mounts above the launchable, what an unticked one must not, what a
    # branch off an ANCESTOR must never contribute, and a library pulled in as substance.
    write(f"{B}/graftdir/game/grafted.txt", "grafted above lm_run\n")
    write(f"{B}/grafthd/game/grafted_hd.txt", "a graft on a graft\n")
    write(f"{B}/graftoff/game/never.txt", "an unticked graft must not mount\n")
    write(f"{B}/graftwrong/game/wrong.txt", "a branch off an ancestor must not mount\n")
    write(f"{B}/graftlib/game/lib.txt", "substance pulled in beneath a graft\n")
    # TAKE: a library whose zip holds more than the matrix takes — only kept.dll (renamed), doc/'s contents and the
    # renamed loose file may appear, under libs/.
    store_zip(f"{B}/lib.zip", {"bin/keep.dll": "taken and renamed\n", "bin/drop.dll": "never taken\n",
                               "doc/readme.txt": "taken: doc/'s contents land in libs/\n"})
    write(f"{B}/libfile.txt", "a loose FILE, taken and renamed\n")
    # A diamond: two nodes contain the same one; it mounts once.
    write(f"{B}/shareddir/diamond.txt", "one occurrence, however many containers\n")
    # A part whose condition is false on the row: pre-ticked, and still never mounted.
    write(f"{B}/graftconflict/game/conflict.txt", "a part whose condition is false must not mount\n")
    # The final chain: a variant that inherits its entry, and a graft that carries one.
    write(f"{B}/inheritdir/game/inherited.txt", "a variant over lm_run, running lm_run's inherited entry\n")
    write(f"{B}/graftentry/game/from_graft_entry.txt", "a graft that is also a way to run\n")
    # FORM delta — REAL ones, generated below by vg_make_delta.
    #
    # A delta reconstructs a COMPLETE archive of what it replaces and hides its BASE, nothing else beneath it.
    # Each delta here gets its own target with a predictable byte view underneath, and its target zip holds
    # the whole tree it is meant to produce.
    store_zip(f"{B}/delta_target.zip", {
        "chain/data.txt":   "base\n",
        "chain/added.txt":  "added by the delta\n",
        "chain/deep/x.txt": "x\n",
    })
    # A delta over TWO bases (BASE_SOURCES): a game folder and its CD music folder, rebuilt as one tree with the
    # music inside (Wild Metal Country's freeware release). The music is large enough that the delta copies it from
    # the second base instead of carrying it, so a base missing or out of order fails the base size check.
    music = "".join(f"cd music sample {i:05d}\n" for i in range(4000))
    store_zip(f"{B}/music.zip", {"track01.wav": music})
    store_zip(f"{B}/multi_target.zip", {"game/data.txt": "base\n", "game/track01.wav": music})
    # Steam depots: one zip per depot, each its own chain, all in the game folder. The language depot's newer build
    # is a delta over its older one; the main depot beneath it is not its base and must still show.
    store_zip(f"{B}/depot_main.zip", {"main/data.pak": "main depot\n"})
    speech = "".join(f"english line {i:05d}\n" for i in range(3000))
    store_zip(f"{B}/lang_v1.zip", {"Localization/english.pak": speech, "Localization/old.pak": "dropped in v2\n"})
    store_zip(f"{B}/lang_v2.zip", {"Localization/english.pak": speech + "english build 2\n"})
    # The synthetic "game" and the synthetic runner binary. probe.sh is mounted at its own sub-target.
    write(f"{B}/probe.sh", PROBE, 0o755)
    # Removals (a file a version no longer has: gen 10's "path": null, an EDIT of one Delete before the node's own
    # files), each made in its turn: the files of a later node, or of the removing node itself, at that path stay.
    write(f"{B}/rm1a/x.txt", "x, as first shipped\n")
    write(f"{B}/rm1a/a.txt", "A\n")
    write(f"{B}/rm1b/b.txt", "B\n")
    write(f"{B}/rm1v2/x.txt", "x, back again\n")
    write(f"{B}/rm2base/Data/old.txt", "old\n")
    write(f"{B}/rm2base/keep.txt", "kept\n")
    write(f"{B}/rm2next/Data/new.txt", "new\n")
    write(f"{B}/rm3tool/gone.txt", "the tool's, in its first version\n")
    write(f"{B}/rm3tool/tool.txt", "the tool\n")
    write(f"{B}/rm3own/gone.txt", "the parent's own\n")
    write(f"{B}/rm4base/saves/old.sav", "the package's old save\n")
    write(f"{B}/rm4base/saves/slot1.sav", "the package's slot\n")
    write(f"{B}/rmprobe.sh", RM_PROBE, 0o755)
    #Drops its own flag then runs the content through an interpreter, so the chain does not depend on the
    #mount preserving an executable bit either.
    write(f"{B}/fakerunner.sh", '#!/bin/sh\n[ "$1" = "--run" ] && shift\nexec /bin/sh "$@"\n', 0o755)

def make_deltas(B, tool):
    """Real .vgdelta files, or None if the generator was not built (the fixture then has no delta coverage)."""
    if not tool or not os.path.isfile(tool):
        return False
    import subprocess
    # over_base: base = base.zip, which it names.
    subprocess.run([tool, f"{B}/over_base.vgdelta", f"{B}/delta_target.zip", f"{B}/base.zip"], check=True)
    # multi: base = base.zip ++ music.zip, the order BASE_SOURCES names them in.
    subprocess.run([tool, f"{B}/multi.vgdelta", f"{B}/multi_target.zip", f"{B}/base.zip", f"{B}/music.zip"], check=True)
    # lang: the language depot's newer build over its older one.
    subprocess.run([tool, f"{B}/lang.vgdelta", f"{B}/lang_v2.zip", f"{B}/lang_v1.zip"], check=True)
    return True

# ---------------------------------------------------------------------------------------------------------
# the node matrix (generation 9: a node is {LABEL, VARIANT?, LAYERS}; its parents are NODE layers; EXEC is
# {label: entry}, each written whole; RECOMMENDED on the card's recommended entry and on a pre-ticked part's INTO)
# ---------------------------------------------------------------------------------------------------------

UID = "90000000000001"
G = "%GameDir%"                             # the game's folder, by anchor (the runner says where it is)
# Both fixture runners lay a guest out the way a wine prefix does: each anchor is a guest (Windows) path — what a
# value naming it reads — and the drive lives at %PrefixRoot%/drive_c in the runner's layout — where a file lands.
ROOTS = {"%GameDir%": "C:\\%PackageUID%", "%Documents%": "C:\\users\\player\\Documents"}
DRIVES = {"C:": "%PrefixRoot%/drive_c"}

def F(path=""):
    """A FILES address."""
    return "FILES/" + path if path else "FILES"

def cid(path):
    """A content file's CID as the importer names it: one 256 KiB chunk or less is one raw leaf, CIDv1 raw sha2-256 —
    what a delta names its base by (every fixture file is that small)."""
    with open(path, "rb") as f:
        data = f.read()
    assert len(data) <= 256 * 1024, path
    return "b" + base64.b32encode(bytes([0x01, 0x55, 0x12, 0x20]) + hashlib.sha256(data).digest()).decode().lower().rstrip("=")

def nodes(B):
    N = []
    def add(label, layers, handle=None, **fields):
        # The readable LABEL doubles as the working-tree handle (the stored "CID"), so NODE layers stay legible;
        # the freeze derives the real CID and remaps every reference to it. A node a CONDITION names needs a handle a
        # condition can carry (a draft handle, "draft-" + 12 hex: a WHEN finds CIDs and draft handles only).
        N.append(dict({"CID": handle or label, "LABEL": label}, **fields, LAYERS=layers))
        return handle or label
    def node(ref, **kw):
        return dict({"NODE": ref}, **kw)

    # ---- identity: the tile, on a "Play" entry of its own; every variant writes its own whole entry and then TAKEs
    # the tile onto it (EXEC/Play/TILE: a deeper address placed over the entry the composition holds)
    add("lm_tile", [{"EXEC": {"Play": {"TILE": {"UID": UID, "TITLE": "Launch Matrix",
                                                "META": {"SERIES": "Fixtures", "YEAR": "2026"}}}}}])
    def tile(entry="Play"):
        return node("lm_tile", TAKE=[["EXEC/Play/TILE", f"EXEC/{entry}/TILE"]] if entry != "Play" else ["EXEC/Play/TILE"])

    # ---- runners: a native terminal, and a two-hop chain through a synthetic "prefix" runner ------------
    # Runs the content through an explicit interpreter rather than exec'ing it directly, so the fixture does
    # not depend on the FUSE mount preserving an executable bit.
    add("lm_runner_native", [
        # The runner sets both: one the launchable overrides, one it REMOVES. Removal has to beat the runner,
        # or a launchable can never get rid of something its runner insists on.
        # LM_GAME_KEEPS_THIS: null is LOAD-BEARING — as an OUTER link of lm_run_chained's chain this runner asks
        # for it to be removed, and the game sets it, so the golden's "LM_GAME_KEEPS_THIS=survived-the-outer-remove"
        # is a real assertion that an outer wrapper cannot strip a key the GAME declared.
        {"ENV": {"LM_RUNNER_ONLY": "from-runner", "LM_SHOULD_BE_GONE": "runner-set-this",
                 "LM_EXEC_ENV": "runner-loses", "LM_GAME_KEEPS_THIS": None}},
        {"EXEC": {"lm_runner_native": {"HOST": "linux64", "GUEST": ["linux64"], "EXE": "/bin/sh",
                                       "ARGS": ["%Content%"], "GUEST_ROOTS": ROOTS, "DRIVES": DRIVES}}}])
    add("lm_runner_content", [{"FILE": "fakerunner.sh", "TARGET": F("runner/fakerunner.sh")}])
    # HOST linux64 / GUEST fixture32 ⇒ running fixture32 content takes two hops: this, then the native one.
    add("lm_runner_prefix", [
        node("lm_runner_content"),
        {"ENV": {"LM_RUNNER_ENV": "set", "LM_FROM_VAR": "%lm_text%", "LM_UNWANTED": None}},
        {"EXEC": {"lm_runner_prefix": {"HOST": "linux64", "GUEST": ["fixture32"],
                                       "EXE": "%RunnerMount%/runner/fakerunner.sh", "ARGS": ["--run"],
                                       "CONTENT_ROOT": "pfx/drive_c/%PackageUID%", "PREFIX_GENERATE": False,
                                       "GUEST_ROOTS": ROOTS, "DRIVES": DRIVES}}}])

    # HOST fixture32 / GUEST fixturevm ⇒ a THREE-hop chain whose first link runs INSIDE lm_runner_prefix's guest:
    # its build mounts at <CONTENT_ROOT>/__runner_<id>__, and its ENV joins the launch's — over the boundary's (the
    # shared LM_RUNNER_ENV), with %RunnerMount% its own build folder as the guest sees it.
    add("lm_runner_inner", [
        {"FILE": "fakerunner.sh", "TARGET": F("inner")},
        {"ENV": {"LM_INNER_ENV": "%RunnerMount%", "LM_RUNNER_ENV": "inner-beats-boundary"}},
        {"EXEC": {"lm_runner_inner": {"HOST": "fixture32", "GUEST": ["fixturevm"],
                                      "EXE": "%RunnerMount%/inner/fakerunner.sh", "ARGS": ["%Content%"]}}}])

    # ---- content: every payload type, every TARGET shape, one file taken out of an archive, deltas ------
    base   = add("lm_c_zip_base", [{"ZIP": "base.zip", "TARGET": F(G), "COMMENT": "the base layer"}])
    patch  = add("lm_c_zip_patch", [node(base), {"ZIP": "patch.zip", "TARGET": F(G)}])
    # One file taken out of an archive and renamed into place: [source, destination] — nothing else of it mounts.
    add("lm_c_carrier", [{"ZIP": "carrier.zip", "TARGET": F("carrier")}])
    subm   = add("lm_c_relocate", [node(patch), node("lm_c_carrier", TAKE=[["FILES/carrier/nested/relocated.txt",
                                                                             "FILES/unpacked/relocated.txt"]], TARGET=F(G))])
    dirl   = add("lm_c_dir", [node(subm), {"DIR": "loosedir", "TARGET": F(G + "/loose")}])
    # A FILE layer's TARGET is the CONTAINING DIRECTORY — the file appears as TARGET/<its name>.
    filel  = add("lm_c_file", [node(dirl), {"FILE": "single.txt", "TARGET": F(G + "/loosefile")}])
    # A DELTA reconstructs a COMPLETE archive from the layers it names by CID (BASE_SOURCES) and hides them inside its
    # target only: the dir under the zip is not its base and shows through.
    masked = add("lm_c_masked_dir", [node(filel), {"DIR": "maskeddir", "TARGET": F(G + "/deltatarget")}])
    dbase  = add("lm_c_delta_base", [node(masked), {"ZIP": "base.zip", "SOURCE": cid(f"{B}/base.zip"), "TARGET": F(G + "/deltatarget")}])
    d1     = add("lm_c_delta", [node(dbase), {"DELTA": "over_base.vgdelta", "TARGET": F(G + "/deltatarget"),
                                              "BASE_SOURCES": [cid(f"{B}/base.zip")]}])
    mbase  = add("lm_c_multi_base", [node(d1), {"ZIP": "base.zip", "SOURCE": cid(f"{B}/base.zip"), "TARGET": F(G + "/multi")},
                                     {"ZIP": "music.zip", "SOURCE": cid(f"{B}/music.zip"), "TARGET": F(G + "/multi/music")}])
    m1     = add("lm_c_multi_delta", [node(mbase), {"DELTA": "multi.vgdelta", "TARGET": F(G + "/multi"),
                                                    "BASE_SOURCES": [cid(f"{B}/base.zip"), cid(f"{B}/music.zip")]}])
    dmain  = add("lm_c_depot_main", [node(m1), {"ZIP": "depot_main.zip", "TARGET": F(G + "/depot")}])
    lang1  = add("lm_c_depot_lang_v1", [node(dmain), {"ZIP": "lang_v1.zip", "SOURCE": cid(f"{B}/lang_v1.zip"), "TARGET": F(G + "/depot")}])
    lang2  = add("lm_c_depot_lang_v2", [node(lang1), {"DELTA": "lang.vgdelta", "TARGET": F(G + "/depot"),
                                                      "BASE_SOURCES": [cid(f"{B}/lang_v1.zip")]}])
    probe  = add("lm_c_probe", [node(lang2), {"FILE": "probe.sh", "TARGET": F(G + "/bin")}], handle="draft-00000c0de000")
    # Un-hydrated content: present only as a CID (a real, well-formed one whose block is simply never in the local
    # store). The engine REFUSES to launch with missing sources, so this hangs off a SIDE BRANCH — only the
    # plan-level launchables contain it.
    remote = add("lm_c_remote", [node(probe), {"ZIP": "never_fetched.zip", "TARGET": F(G + "/remote"),
                                               "SOURCE": "bafkreib52upmn2n6u65qll6mmj2dft4ddgnvrkcvyhiczcbjlrv2lu766e"}])
    add("lm_unhydrated", [node(remote)])

    # ---- VARS: defaults, UI kinds, cross-reference, a gated value -----------------------------------------
    v1 = add("lm_v_text", [node(probe), {"VARS": {"lm_text": {"DEFAULT": "hello",
                                                              "UI": {"LABEL": "Text", "CONTROL": "text", "SECTION": "Matrix"}}}}])
    v2 = add("lm_v_enum", [node(v1), {"VARS": {"lm_mode": {"DEFAULT": "beta", "UI": {
        "LABEL": "Mode", "CONTROL": "enum", "SECTION": "Matrix",
        "CHOICES": [{"LABEL": "Alpha", "VALUE": "alpha"}, {"LABEL": "Beta", "VALUE": "beta"}]}}}}])
    v3 = add("lm_v_bool", [node(v2), {"VARS": {"lm_flag": {"DEFAULT": "1",
                                                           "UI": {"LABEL": "Flag", "CONTROL": "bool", "SECTION": "Matrix"}}}}])
    # A DEFAULT that references other variables — resolution is a fixpoint, so forward order must not matter.
    v4 = add("lm_v_derived", [node(v3), {"VARS": {"lm_derived": {"DEFAULT": "%lm_text%-%lm_mode%"}}}])
    # A declaration's WHEN gates its VALUE (to ""), inside the fixpoint.
    v5 = add("lm_v_conditional", [node(v4), {"VARS": {"lm_conditional": {"DEFAULT": "on-because-beta",
                                                                         "WHEN": "%lm_mode% == beta"}}}])

    # ---- EDIT: text modes and binary modes, applied at their position in the fold -------------------------
    fe1 = add("lm_fe_config", [node(v5), {"EDIT": [{"MODE": "ConfigWrite", "KEY": "Setting=", "VALUE": "1"},
                                                   {"MODE": "ConfigWrite", "KEY": "FromVar=", "VALUE": "%lm_derived%"}],
                                          "TARGET": F(G + "/game/config.ini")}])
    fe2 = add("lm_fe_overwrite", [node(fe1), {"EDIT": [{"MODE": "Overwrite", "VALUE": "overwritten by the matrix\n"}],
                                              "TARGET": F(G + "/game/written.txt")}])
    fe3 = add("lm_fe_append", [node(fe2), {"EDIT": [{"MODE": "AppendLine", "VALUE": "; appended once",
                                                     "COMMENT": "idempotent by contract"}],
                                           "TARGET": F(G + "/game/config.ini")}])
    # A relative TARGET: relative to where the node landed (here the mount root).
    fe4 = add("lm_fe_relative", [node(fe3), {"EDIT": [{"MODE": "Overwrite", "VALUE": "relative target\n"}],
                                             "TARGET": F("relative.txt")}])
    # A gated layer: inert unless the flag is on. A layer WHEN reads only phase-1 variables (ungated VARS reached
    # through ungated NODE layers) — lm_flag is one. The bug class: a WHEN that reads inert and fires anyway.
    fe5 = add("lm_fe_when", [node(fe4), {"EDIT": [{"MODE": "Overwrite", "VALUE": "flag was on\n"}],
                                         "TARGET": F(G + "/game/conditional.txt"), "WHEN": "%lm_flag% == 1"}])
    # Binary modes name their bytes differently: Replace->REPLACE, Poke->VALUE, Cave->PAYLOAD.
    bp = add("lm_bp", [node(fe5), {"FILE": "disc.img", "TARGET": F(G + "/game/media")},
        {"EDIT": [{"MODE": "Poke", "OFFSET": "0x8924", "EXPECT": "05", "VALUE": "07",
                   "COMMENT": "one byte of a disc image: served as the mount reads it"}],
         "TARGET": F(G + "/game/media/disc.img")}, {"EDIT": [
        {"MODE": "Replace", "OFFSET": "0x401000", "EXPECT": "000102", "REPLACE": "aabbcc",
         "COMMENT": "VA replace behind an EXPECT guard"},
        {"MODE": "Poke", "OFFSET": "0x401010", "VALUE": "ff"},
        # EXPECT must be >= 5 bytes: the patcher replaces it with a jmp rel32 to the cave.
        {"MODE": "Cave", "OFFSET": "0x401020", "EXPECT": "2021222324", "PAYLOAD": "9090",
         "CAVE": "auto", "COMMENT": "cave into section slack the patcher picks itself"}],
        "TARGET": F(G + "/game/patch.exe")}])

    # ---- REG: both views, a default value, a key-only entry, a gated layer, a layer KEY ---------------------
    reg = add("lm_reg", [node(bp),
        {"REG": {"HKLM\\Software\\LaunchMatrix": {"Value": "plain", "Number": "dword:0000002a", "FromVar": "%lm_mode%"}},
         "ARCH": ["32", "64"], "COMMENT": "written into both views"},
        {"REG": {"HKCU\\Software\\LaunchMatrix": {"": "this is the key's DEFAULT value"},
                 "HKCU\\Software\\LaunchMatrix\\EmptyKey": {}},
         "ARCH": ["64"]},
        {"KEY": "HKLM\\Software", "REG": {"LaunchMatrixConditional": {"Only": "when the flag is on"}},
         "ARCH": ["64"], "WHEN": "%lm_flag% == 1"}])

    # ---- DLL ---------------------------------------------------------------------------------------------
    dll = add("lm_dll", [node(reg), {"DLL": {"ddraw": "n,b", "dinput8": "n,b", "winmm": "b,n", "broken": ""}}])

    # ---- KEEP: a dir, a single file, a machine-local dir (CLOUD false), registry keys -------------------
    per = add("lm_keep", [node(dll), {"KEEP": {
        F(G + "/game/saves/"): {"NAME": "Saves"},
        F(G + "/game/config.ini"): {"NAME": "Config"},
        F(G + "/game/shadercache/"): {"NAME": "ShaderCache", "CLOUD": False},
        "REG/HKCU\\Software\\LaunchMatrix": True,
        "REG/HKLM\\Software\\LaunchMatrix": {"ARCH": ["32", "64"]}}}])

    # ---- TAKE: a library contained selectively and placed. Left-strip: a file lands under its own name, a
    # directory's CONTENTS ("FILES/doc/") land at the target; a pair renames. Facts are taken too: lm_lib_var
    # arrives, lm_lib_hidden does not; the DLL is not taken at all.
    add("lm_lib", [{"ZIP": "lib.zip"}, {"FILE": "libfile.txt"},
                   {"VARS": {"lm_lib_var": {"DEFAULT": "from-the-library"}, "lm_lib_hidden": {"DEFAULT": "not-taken"}}},
                   {"DLL": {"libonly": "n"}}])
    lib = add("lm_uses_lib", [node(per), node("lm_lib", TAKE=[["FILES/bin/keep.dll", "FILES/kept.dll"], "FILES/doc/",
                                                               ["FILES/libfile.txt", "FILES/renamed.txt"], "VARS/lm_lib_var"],
                                               TARGET=F(G + "/libs"))])
    # ---- a diamond: two containers, one occurrence (at its first position)
    add("lm_shared", [{"DIR": "shareddir", "TARGET": F(G + "/shared")}])
    add("lm_diamond_a", [node("lm_shared")])
    add("lm_diamond_b", [node("lm_shared")])
    dia = add("lm_diamond", [node(lib), node("lm_diamond_a"), node("lm_diamond_b")])

    # ---- ENV beneath the launchable: it folds along the resolution, so it reaches the process unless a later
    # layer overrides (LM_OVERRIDDEN) or removes (LM_REMOVED_ABOVE) it.
    # A value naming an anchor reads the guest path (LM_GAMEDIR = C:\\<UID>); a file placed at an anchor lands where
    # the runner's drive lives (%Documents% → <PrefixRoot>/drive_c/users/player/Documents).
    # XDG_DATA_HOME: a package's own value beats the sandbox's private-home default (it points it into the runtime
    # to KEEP what lands there).
    grp = add("lm_group", [node(dia), {"ENV": {"LM_FOLDED": "from-below", "LM_OVERRIDDEN": "below",
                                               "LM_REMOVED_ABOVE": "set-below", "LM_GAMEDIR": "%GameDir%",
                                               "XDG_DATA_HOME": "%RuntimePath%/lm-xdg-data"}},
                           {"FILE": "single.txt", "TARGET": F("%Documents%/lm")}])

    def play(host, exe, args, **kw):
        return {"EXEC": {"Play": dict({"HOST": host, "EXE": exe, "ARGS": args}, **kw)}}

    # ---- variants --------------------------------------------------------------------------------------
    # (1) the whole matrix, on the native runner (plan only: it contains the un-hydrated branch).
    # (the card's recommended row)
    add("lm_all", [node(grp), node("lm_unhydrated"),
                   {"ENV": {"LM_EXEC_ENV": "does-this-arrive"}},
                   play("linux64", G + "/probe.sh", ["--matrix", "%lm_derived%"], RECOMMENDED=True), tile()],
        VARIANT="lm_all")
    # (2) THE RUNTIME CASE: mounts for real and runs the probe, whose stdout is its own golden. WORKDIR anchors
    # the probe's report; its own ENV (with a %var%) is the end-to-end proof a game's environment reaches it.
    add("lm_run", [node(grp),
                   {"ENV": {"LM_EXEC_ENV": "arrived", "LM_FROM_VAR": "%lm_derived%", "LM_OVERRIDDEN": "above",
                            "LM_SHOULD_BE_GONE": None, "LM_REMOVED_ABOVE": None}},
                   play("linux64", G + "/bin/probe.sh", ["--matrix", "%lm_derived%"], WORKDIR=G), tile()],
        VARIANT="lm_run")
    # (3) THE RUNTIME TWO-HOP CASE: the same resolution through the chain; its ENV collides with the OUTER link's
    # on purpose — the game's value must survive (an exec-time property no plan can show).
    add("lm_run_chained", [node(grp),
                           {"ENV": {"LM_EXEC_ENV": "game-beats-the-outer-link",
                                    "LM_GAME_KEEPS_THIS": "survived-the-outer-remove"}},
                           play("fixture32", G + "/bin/probe.sh", ["--chained"], WORKDIR=G), tile()],
        VARIANT="lm_run_chained")
    # (4) the matrix through the two-hop chain, plus the un-hydrated branch (plan only).
    add("lm_chained", [node(grp), node("lm_unhydrated"),
                       {"ENV": {"LM_EXEC_ENV": "game-wins-over-the-chain"}},
                       play("fixture32", G + "/probe.sh", []), tile()],
        VARIANT="lm_chained")
    # (5) the minimum that can launch at all — the control case a regression shows up against first.
    add("lm_minimal_content", [{"ZIP": "base.zip", "TARGET": F(G)}])
    add("lm_minimal", [node("lm_minimal_content"), play("linux64", G + "/game/data.txt", []), tile()],
        VARIANT="lm_minimal")
    # (5b) a nested chain [lm_runner_inner, lm_runner_prefix, native] (plan only): the plan's RunnerEnv shows the
    # inner runner's ENV arriving, over the boundary's.
    add("lm_nested", [node("lm_minimal_content"), play("fixturevm", G + "/game/data.txt", []), tile()],
        VARIANT="lm_nested")
    # (6) a BLOCKED variant: it contains a part whose INTO (lm_minimal) its composition does not hold — the launch
    # is refused, naming the reason.
    add("lm_blocked", [node("lm_minimal_content"), node("lm_graft_elsewhere"),
                       play("linux64", G + "/game/data.txt", []), tile()],
        VARIANT="lm_blocked")
    # (7) a variant over lm_run that declares no entry: it runs lm_run's (contained), mounts lm_run's whole
    # resolution plus its own dir — and is NOT offered lm_run's parts: a part goes INTO lm_run exactly (the hard
    # link), and an end containing lm_run is another end.
    add("lm_inherits", [node("lm_run"), {"DIR": "inheritdir", "TARGET": F(G)}], VARIANT="lm_inherits")
    # (8) REMOVALS, laid node by node, each made in its turn (the mount hides the path in what lies beneath the
    # removal; a later node's files, and the removing node's own, stay). How gen 10 writes a "path": null.
    # Case 1: removed in one version (over a node that takes two), given again in the next: x.txt is the next's.
    add("lm_rm1_a", [{"DIR": "rm1a", "TARGET": F(G + "/rm1")}])
    add("lm_rm1_b", [{"DIR": "rm1b", "TARGET": F(G + "/rm1")}])
    add("lm_rm1_both", [node("lm_rm1_a"), node("lm_rm1_b")])
    add("lm_rm1_v1", [node("lm_rm1_both"), {"EDIT": [{"MODE": "Delete"}], "TARGET": F(G + "/rm1/x.txt")}])
    add("lm_rm1_v2", [node("lm_rm1_v1"), {"DIR": "rm1v2", "TARGET": F(G + "/rm1")}])
    # Case 2: a node that removes a folder and gives a file inside it: the new file stays, the old one goes.
    add("lm_rm2_base", [{"DIR": "rm2base", "TARGET": F(G + "/rm2")}])
    add("lm_rm2_next", [node("lm_rm2_base"), {"EDIT": [{"MODE": "Delete"}], "TARGET": F(G + "/rm2/Data")},
                        {"DIR": "rm2next", "TARGET": F(G + "/rm2")}])
    # Case 3: a parent's own file, then a chain taken after it whose second node removes that path: laid in its turn,
    # the removal is above the parent's own file too, so neither shows.
    add("lm_rm3_tool1", [{"DIR": "rm3tool", "TARGET": F(G + "/rm3")}])
    add("lm_rm3_tool2", [node("lm_rm3_tool1"), {"EDIT": [{"MODE": "Delete"}], "TARGET": F(G + "/rm3/gone.txt")}])
    add("lm_rm3_parent", [{"DIR": "rm3own", "TARGET": F(G + "/rm3")}, node("lm_rm3_tool2")])
    # Case 4: a removal inside a kept folder: made by the mount in the package's layers, so the launch neither refuses it nor
    # is marked failed, and the kept folder (the user's, above) is not touched.
    add("lm_rm4_base", [{"DIR": "rm4base", "TARGET": F(G + "/rm4")}])
    add("lm_rm4_next", [node("lm_rm4_base"), {"EDIT": [{"MODE": "Delete"}], "TARGET": F(G + "/rm4/saves/old.sav")}])
    add("lm_removals", [node("lm_rm1_v2"), node("lm_rm2_next"), node("lm_rm3_parent"), node("lm_rm4_next"),
                        {"KEEP": {F(G + "/rm4/saves/"): {"NAME": "RmSaves"}}},
                        {"FILE": "rmprobe.sh", "TARGET": F(G + "/bin")},
                        play("linux64", G + "/bin/rmprobe.sh", ["--removals"], WORKDIR=G), tile()],
        VARIANT="lm_removals")

    # ---- parts: a node whose list begins with INTO (what it goes into) -------------------------------------
    # Offered to the end it goes INTO (or with a part it goes into applied), applied above the variant (parts
    # are a set, applied after what they go into); a fresh instance ticks the ones whose INTO says RECOMMENDED. The probe's "mounted tree" is the proof: grafted.txt, grafted_hd.txt (a part of a part: offered once
    # lm_graft_on is applied) and lib.txt (a library the part contains) appear; never.txt (offered, not
    # recommended) does not, and elsewhere.txt (INTO lm_minimal) is offered to lm_minimal only.
    add("lm_graft_on", [{"INTO": ["lm_run"], "RECOMMENDED": True}, {"DIR": "graftdir", "TARGET": F(G)},
                        {"ENV": {"LM_GRAFT_ENV": "grafted"}}])          # a ticked graft's ENV composes above the variant's
    add("lm_graft_hd", [{"INTO": ["lm_graft_on"], "RECOMMENDED": True}, {"DIR": "grafthd", "TARGET": F(G)}])
    add("lm_graft_off", [{"INTO": ["lm_run"]}, {"DIR": "graftoff", "TARGET": F(G)}])
    # Offered and pre-ticked — but its condition says "never with" something lm_run contains, so it does not apply.
    add("lm_graft_conflict", [{"INTO": ["lm_run"], "WHEN": probe + " == false", "RECOMMENDED": True},
                              {"DIR": "graftconflict", "TARGET": F(G)}])
    add("lm_graft_elsewhere", [{"INTO": ["lm_minimal"], "RECOMMENDED": True}, {"DIR": "graftwrong", "TARGET": F(G)}])
    add("lm_graft_lib", [{"DIR": "graftlib", "TARGET": F(G)}])
    add("lm_graft_uses_lib", [{"INTO": ["lm_run"], "RECOMMENDED": True}, node("lm_graft_lib")])
    # A graft that CARRIES an entry (a mod loader): a ROW under the card it takes its tile from, never a part to
    # tick. Launched, it is lm_run with it applied (and lm_run's pre-ticked parts); its entry runs. Its ENV composes
    # above lm_run's.
    add("lm_graft_entry", [{"INTO": ["lm_run"]}, {"DIR": "graftentry", "TARGET": F(G)},
                           {"ENV": {"LM_EXEC_ENV": "from-the-graft-entry"}},
                           {"EXEC": {"lm_graft_entry": {"HOST": "linux64", "EXE": G + "/bin/probe.sh",
                                                        "ARGS": ["--via-graft-entry"], "WORKDIR": G}}},
                           tile("lm_graft_entry")],
        VARIANT="lm_graft_entry")
    return N

def main():
    if len(sys.argv) < 2:
        print("usage: make_fixture.py <data-dir>", file=sys.stderr); return 2
    Data = os.path.abspath(sys.argv[1])
    # Deliberately NOT under <data>/LIBRARY: that tree belongs to managed (CID) sources, and a bundle sitting
    # inside it is treated as one of their packages and indexed through the source rather than as a local path.
    Bundle = f"{Data}/fixture/[90000000000001] Launch Matrix"
    if os.path.isdir(f"{Data}/fixture"): shutil.rmtree(f"{Data}/fixture")
    os.makedirs(Bundle, exist_ok=True)
    make_content(Bundle)
    tool = os.environ.get("VG_MAKE_DELTA") or os.path.join(
        os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))),
        "build", "vg_make_delta")
    if not make_deltas(Bundle, tool):
        print(f"make_fixture: {tool} missing — build vg_make_delta; the fixture needs REAL deltas",
              file=sys.stderr)
        return 3
    for n in nodes(Bundle):                              # one node per file: the file IS the node's block
        with open(f"{Bundle}/{n['LABEL']}.json", "w") as Out:
            json.dump(n, Out, indent=2)
            Out.write("\n")

    # A config with exactly ONE package source: the fixture. The default sources are CIDs, and leaving them in
    # would make the harness depend on the network and on whatever the library happens to contain today — the
    # opposite of a fixture. A source with no CID is a plain local folder under <data>/LIBRARY/<NAME>.
    # The bundle is registered as a LOCAL package (GlobalConfig "LIBRARY"), not as a package SOURCE: a source
    # must carry a CID and is fetched over the network, which a fixture must never depend on. A local entry is
    # just a path, indexed directly.
    Cfg = {
        "Settings": {
            "LanEnabled": False,
            "IPFS": {"Enabled": False},
        },
        "LIBRARY": [{"PATH": Bundle}],
    }
    with open(f"{Data}/GlobalConfig.JSON", "w") as F:
        json.dump(Cfg, F, indent=4)
        F.write("\n")
    print(f"fixture written: {Bundle}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
