#ifndef NODELOWER_H
#define NODELOWER_H

#include <nlohmann/json.hpp>

#include <utility>
#include <vector>
#include <functional>
#include <string>

namespace Fold { struct Plan; }

// ---------------------------------------------------------------------------
// NodeLower — the schema front-end (MetaPackageFormat generation 6).
//
// On disk a node is {CID, LABEL, VARIANT?, RECOMMENDED?, LAYERS}; each layer has exactly one type key (ZIP FILE
// DELTA DIR NODE EDIT REG VARS ENV DLL EXEC KEEP ANY NOT) and may carry WHEN. The launch engine consumes its own
// internal vocabulary of layer ops ("VFSZipLayer", "FileEdit", "BinaryPatch", "RegEdit", "DllOverride", "CustomVar",
// "DeclarePersist") — never written to disk. This file is the one bridge:
//   * CheckNode — the vocabulary: one type key per layer, the fields each type allows, well-typed values;
//   * LowerNode — a node's OWN layers as engine ops, where they land relative to the node (content bookkeeping);
//   * LowerPlan — a RESOLVED plan (Fold::Resolve) as engine ops, placed, and mapped from guest coordinates into the
//     runner's layout (its GUEST_ROOTS): what a launch mounts and applies;
//   * LowerEntry — one EXEC entry as the exec block the engine runs.
// ---------------------------------------------------------------------------

namespace NodeLower
{

//"" when the node is well-formed, else why not (naming the layer). A malformed node is indexed with the reason and
//never routed through.
std::string CheckNode(const nlohmann::ordered_json &J, const std::string &NodeId, const std::string &Label = std::string());

//The node's own layers as engine ops (a node that fails CheckNode lowers to nothing). Targets stay as authored
//(guest coordinates, relative to the node); EXEC, ENV, NODE, ANY, NOT lower to nothing — they are folded facts.
nlohmann::ordered_json LowerNode(const nlohmann::ordered_json &J, const std::string &NodeId);

//An EXEC entry → the engine's exec block. A launchable entry lowers to {PLATFORM, CONTENTPATH, EXEARGS, WORKDIR,
//LABEL}; a runner entry (non-empty GUEST) to {HOST, GUEST, EXECUTABLE, ARGS, CONTENT_ROOT, PREFIX_GENERATE,
//UNIFIED_RUNTIME, GUEST_ROOTS, DRIVES, LABEL}. Paths stay as the package wrote them (by anchor).
nlohmann::ordered_json LowerEntry(const nlohmann::ordered_json &Entry, const std::string &Label);

//A resolved plan → the engine's ordered ops: content (PATH absolute from the node's bundle dir; TARGET and SUBMOUNT
//destinations as the package addresses them — by anchor; the launch maps them into the runner's layout once
//substituted, LaunchResolver::GuestToLayout), EDIT ops as FileEdit/BinaryPatch in fold order, the folded registry as
//RegEdit per key, DllOverride, CustomVar per declaration (fold order), and KEEP as DeclarePersist. A FileEdit/RegEdit
//whose address lies inside a user-owned (KEEP) subtree but is taken back by a more specific KEEP false is marked
//OVERRIDE: it is re-applied after the user's state is restored — the package owns it.
//A removal (a Delete with no WHEN: gen 10's "path": null, a map's chain's removals) is made in its turn, by the mount, kept
//address or not: it is no edit, but a path in the REMOVES of the content op laid last before it — gone from every content
//layer of this plan up to and with that op, never from one laid after it — the plan's first content op marked PLAN_START.
//Each removal is held once; the mount's spec makes them one list (ManifestModel::SpecRemovals; VidyaGodFS's Removal).
//RemovalHides false: the layers' mount places alone — no removal in REMOVES, nor in the edits — for a caller that only
//places the lists and makes the removals itself (the builder's proof). A launch never asks that.
nlohmann::ordered_json LowerPlan(const Fold::Plan &P, bool RemovalHides = true);
//LowerPlan's content ops alone, each with its item's place in P.Seq: an item mounts whole at its target, through the
//submounts a TAKE leaves, or — no TAKE showing it, but a delta in this launch reading it — for its bytes only
//(BYTES_ONLY), once per file. An item nothing shows and nothing reads has none. The launch's mount spec and the
//validator's are built from these, so the two describe one tree. Removals ride on them as REMOVES and PLAN_START (above).
//RemovalHides: as LowerPlan's (false: no REMOVES; a LEAVE's leave-outs and a re-provided copy's places stay in HIDE).
std::vector<std::pair<size_t, nlohmann::ordered_json>> ContentOps(const Fold::Plan &P, bool RemovalHides = true);

//Is Address (a FILES/… or REG/… address, guest coordinates) owned by the user under this KEEP fold? The most
//specific KEEP entry covering it decides; nothing covering it ⇒ package-owned.
bool UserOwned(const nlohmann::ordered_json &Keep, const std::string &Address);

//Does removing Address (a FILES/… address) reach the user's state: is it owned, inside a kept folder (taken back or
//not: a kept folder is served live, so a deletion there lands in the user's store), or does a kept address lie under
//it? A Delete op may touch none of these (spec 06 §6.2). Non-empty: the kept address it meets.
std::string KeptUnder(const nlohmann::ordered_json &Keep, const std::string &Address);

//The address an EDIT op writes (Target: the placed file, FILES namespace stripped): a keyed op (ConfigWrite, JsonSet)
//writes one key of the file — FILES/<file>#<KEY>; every other op writes the whole file.
std::string EditAddress(const nlohmann::ordered_json &Op, const std::string &Target);

} // namespace NodeLower

#endif // NODELOWER_H
