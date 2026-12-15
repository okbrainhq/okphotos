// lib/fileops.js - shared photo file operations (Delete with verification confirmation,
// Duplicate, and Create virtual copy) used by Library (grid + filmstrip) and Develop (filmstrip).
import {count, plural} from "./format.js";

const BATCH_CHUNK = 500;

function uniqueValidIds(ids) {
  const out = [];
  const seen = new Set();
  for (const id of ids || []) {
    if (Number.isSafeInteger(id) && id > 0 && !seen.has(id)) {
      seen.add(id);
      out.push(id);
    }
  }
  return out;
}

// Pure helper (unit-tested under Node): computes the exact confirmation dialog copy for a
// delete selection, accounting for virtual copies, expanded RAW+JPEG stacks (including any
// virtual copies attached to hidden stack partners), and surviving virtual copies linked to
// selected masters.
export function buildDeleteConfirmation(assets, requestedIds, expandedStackIds = null) {
  const ids = uniqueValidIds(requestedIds);
  const byId = new Map((assets || []).filter(Boolean).map((a) => [a.id, a]));
  const idSet = new Set(ids);
  const masters = [];
  const vcopies = [];
  for (const id of ids) {
    const a = byId.get(id);
    if (a?.copy_of) vcopies.push(a);
    else masters.push(a || {id, name: `Photo ${id}`});
  }

  // Resolve extra stack members that with_stack: true will bring in.
  const extraStackMasters = [];
  const extraStackSeen = new Set();
  if (Array.isArray(expandedStackIds) && expandedStackIds.length) {
    for (const sid of uniqueValidIds(expandedStackIds)) {
      if (idSet.has(sid) || extraStackSeen.has(sid)) continue;
      extraStackSeen.add(sid);
      const member = byId.get(sid);
      if (member && !member.copy_of) extraStackMasters.push(member);
    }
  } else {
    // Also discover any resolved non-requested stack partners present in `assets`.
    const selectedStacks = new Set();
    for (const m of masters) {
      if (m.stack && m.stack.count > 1 && m.stack.id != null) selectedStacks.add(m.stack.id);
    }
    if (selectedStacks.size) {
      for (const a of byId.values()) {
        if (idSet.has(a.id) || a.copy_of || extraStackSeen.has(a.id)) continue;
        if (a.stack && selectedStacks.has(a.stack.id)) {
          extraStackSeen.add(a.id);
          extraStackMasters.push(a);
        }
      }
    }
  }

  // Count extra stack files from resolved partners when available, or fall back to stack.count.
  const stackSeen = new Map();
  for (const m of masters) {
    if (!m.stack || !(m.stack.count > 1)) continue;
    const sid = m.stack.id;
    const prev = stackSeen.get(sid) || {count: m.stack.count, inSel: 0};
    prev.inSel++;
    stackSeen.set(sid, prev);
  }
  let declaredStackExtra = 0;
  for (const st of stackSeen.values()) {
    declaredStackExtra += Math.max(0, st.count - st.inSel);
  }
  const stackExtra = Math.max(extraStackMasters.length, declaredStackExtra);

  // Surviving virtual copies of ALL affected masters (selected masters + hidden stack partners)
  // that are not already in the selection.
  const allAffectedMasters = [...masters, ...extraStackMasters];
  const selectedVCsByMaster = new Map();
  for (const vc of vcopies) {
    selectedVCsByMaster.set(vc.copy_of, (selectedVCsByMaster.get(vc.copy_of) || 0) + 1);
  }
  let extraCopies = 0;
  for (const m of allAffectedMasters) {
    const totalVC = Number(m.virtual_copy_count) || 0;
    if (totalVC <= 0) continue;
    const already = selectedVCsByMaster.get(m.id) || 0;
    extraCopies += Math.max(0, totalVC - already);
  }

  const mCount = masters.length;
  const vcCount = vcopies.length;
  const totalCount = idSet.size;
  const affectedMasterIds = allAffectedMasters.map((m) => m.id);

  if (mCount === 0 && vcCount === 1) {
    const vc = vcopies[0];
    return {
      title: `Delete virtual copy “${vc.name}”?`,
      message: "Removes this virtual copy and its independent edits from the catalog. The underlying original file is not touched.",
      confirmLabel: "Delete virtual copy",
      mastersCount: 0,
      vcopiesCount: 1,
      stackExtra: 0,
      extraCopies: 0,
      needsWithCopies: false,
      affectedMasterIds: [],
    };
  }
  if (mCount === 0 && vcCount > 1) {
    return {
      title: `Delete ${count(vcCount)} virtual copies?`,
      message: `Removes ${count(vcCount)} virtual copies and their independent edits from the catalog. Underlying original files are not touched.`,
      confirmLabel: "Delete virtual copies",
      mastersCount: 0,
      vcopiesCount: vcCount,
      stackExtra: 0,
      extraCopies: 0,
      needsWithCopies: false,
      affectedMasterIds: [],
    };
  }

  const parts = [];
  if (vcCount === 0) {
    parts.push(
      mCount === 1
        ? "Moves this photo to the trash. Nothing is permanently deleted from disk until you empty the trash in Storage."
        : `Moves ${count(mCount)} photos to the trash. Nothing is permanently deleted from disk until you empty the trash in Storage.`,
    );
  } else {
    parts.push(
      `Moves ${plural(mCount, "original photo")} to the trash (recoverable in Storage until you empty the trash) and removes ${plural(vcCount, "virtual copy", "virtual copies")}.`,
    );
  }
  if (stackExtra > 0) {
    parts.push(`Also moves ${plural(stackExtra, "paired stack file")} to the trash.`);
  }
  if (extraCopies > 0) {
    parts.push(
      mCount === 1 && stackExtra === 0
        ? `Its ${plural(extraCopies, "virtual copy", "virtual copies")} sharing this file will also be moved to the trash.`
        : `Also moves ${plural(extraCopies, "virtual copy", "virtual copies")} sharing these files to the trash.`,
    );
  }

  return {
    title: vcCount === 0
      ? (mCount === 1 ? `Delete “${masters[0].name}”?` : `Delete ${count(mCount)} photos?`)
      : `Delete ${count(totalCount)} items?`,
    message: parts.join(" "),
    confirmLabel: vcCount === 0 ? "Move to trash" : "Delete",
    mastersCount: mCount,
    vcopiesCount: vcCount,
    stackExtra,
    extraCopies,
    needsWithCopies: extraCopies > 0,
    affectedMasterIds,
  };
}

// Fetches fresh summary objects for every requested id PLUS every hidden partner of any collapsed
// stack that with_stack: true will include. Throws if any required summary cannot be resolved so
// deletion never proceeds with an inaccurate confirmation prompt.
export async function resolveDeleteTargets(api, ids) {
  const unique = uniqueValidIds(ids);
  const out = new Map();
  const fetchBatch = async (batchIds) => {
    for (let i = 0; i < batchIds.length; i += BATCH_CHUNK) {
      const chunk = batchIds.slice(i, i + BATCH_CHUNK);
      const r = await api.post("/api/assets/batch", {ids: chunk}, {quiet: true});
      for (const a of r.items || []) out.set(a.id, a);
    }
  };
  await fetchBatch(unique);
  const missing = unique.filter((id) => !out.has(id));
  if (missing.length) {
    throw new Error(`Could not load details for ${plural(missing.length, "selected photo")} before deleting.`);
  }

  // Resolve hidden members of any multi-photo stack so their virtual_copy_count is accounted for.
  const stacksChecked = new Set();
  const stackReps = [];
  for (const id of unique) {
    const a = out.get(id);
    if (!a || a.copy_of || !a.stack || !(a.stack.count > 1)) continue;
    const key = a.stack.id ?? id;
    if (stacksChecked.has(key)) continue;
    stacksChecked.add(key);
    stackReps.push(a.id);
  }
  const extraStackIds = [];
  const extraSeen = new Set(unique);
  for (const repId of stackReps) {
    const r = await api.get(`/api/assets/${repId}`, {quiet: true});
    const members = r?.asset?.stack_members;
    if (!Array.isArray(members) || members.length < 2) {
      throw new Error(`Could not verify paired stack members for photo ${repId} before deleting.`);
    }
    for (const mid of members) {
      if (Number.isSafeInteger(mid) && mid > 0 && !extraSeen.has(mid)) {
        extraSeen.add(mid);
        extraStackIds.push(mid);
      }
    }
  }
  if (extraStackIds.length) {
    await fetchBatch(extraStackIds);
    const missingExtra = extraStackIds.filter((id) => !out.has(id));
    if (missingExtra.length) {
      throw new Error(`Could not load details for ${plural(missingExtra.length, "paired stack file")} before deleting.`);
    }
  }
  return {summaries: [...out.values()], expandedStackIds: extraStackIds};
}

export async function confirmAndDeleteAssets({api, ui, ids, beforeDelete = null}) {
  const unique = uniqueValidIds(ids);
  if (!unique.length) return {cancelled: true, ids: []};
  let resolved;
  try {
    resolved = await resolveDeleteTargets(api, unique);
  } catch (err) {
    ui.toast({
      kind: "error",
      id: "fileops-delete-verify",
      title: "Could not verify photos before deleting",
      message: err?.message || "Try again once the daemon is reachable.",
    });
    return {cancelled: true, aborted: true, ids: unique};
  }
  const plan = buildDeleteConfirmation(resolved.summaries, unique, resolved.expandedStackIds);
  const ok = await ui.confirm({
    title: plan.title,
    message: plan.message,
    confirmLabel: plan.confirmLabel,
    destructive: true,
  });
  if (!ok) return {cancelled: true, ids: unique, plan};
  if (beforeDelete) {
    const proceed = await beforeDelete(plan);
    if (proceed === false) return {cancelled: true, ids: unique, plan};
  }
  const body = {ids: unique, trashed: true, with_stack: true};
  if (plan.needsWithCopies) body.with_copies = true;
  const res = await api.post("/api/assets/trash", body);
  const affectedIds = (res.assets || []).map((a) => a.id);
  const deletedOnly = (res.assets || []).length > 0 && (res.assets || []).every((a) => a.deleted);
  ui.toast({
    kind: "success",
    id: "fileops-delete",
    title: deletedOnly
      ? (affectedIds.length === 1 ? "Virtual copy deleted" : `${count(affectedIds.length)} virtual copies deleted`)
      : (affectedIds.length === 1 ? "Moved to trash" : `Moved ${count(affectedIds.length)} items to trash`),
    message: deletedOnly
      ? "The underlying original file was not touched."
      : "Restore from Storage → Trash or empty trash to permanently remove.",
    timeout: 3000,
  });
  return {cancelled: false, ids: affectedIds.length ? affectedIds : unique, result: res, plan};
}

export async function createVirtualCopies({api, ui, ids, beforeRun = null}) {
  const unique = uniqueValidIds(ids);
  if (!unique.length) return null;
  if (beforeRun) {
    const ok = await beforeRun();
    if (ok === false) return null;
  }
  const res = await api.post("/api/assets/virtual-copy", {ids: unique});
  const created = res.assets || [];
  if (created.length) {
    ui.toast({
      kind: "success",
      id: "fileops-vcopy",
      title: created.length === 1 ? `Created virtual copy “${created[0].name}”` : `Created ${count(created.length)} virtual copies`,
      message: "Shares the underlying file with independent edits and exports.",
      timeout: 2600,
    });
  }
  return created;
}

export async function duplicateAssets({api, ui, ids, beforeRun = null}) {
  const unique = uniqueValidIds(ids);
  if (!unique.length) return null;
  if (beforeRun) {
    const ok = await beforeRun();
    if (ok === false) return null;
  }
  const res = await api.post("/api/assets/duplicate", {ids: unique});
  const created = res.assets || [];
  if (created.length) {
    ui.toast({
      kind: "success",
      id: "fileops-duplicate",
      title: created.length === 1 ? `Duplicated as “${created[0].name}”` : `Duplicated ${count(created.length)} photos`,
      message: "Created independent file copy with current edits and marks.",
      timeout: 2600,
    });
  }
  return created;
}
