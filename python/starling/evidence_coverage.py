"""Budgeted multi-session evidence selection over native observer results."""

from __future__ import annotations

import re


_SYNTHESIS = re.compile(
    r"\b(?:how many|how long|how (?:has|have|did).{0,100}chang\w*|"
    r"how much.{0,100}(?:total|altogether)|between|across|both|compare|"
    r"before|after|first|most recent|latest|over time|together|difference|"
    r"different|evolved|count)\b"
    r"|多少|几次|多久|之前|之后|最早|最近|变化|分别|比较",
    re.IGNORECASE,
)
_QUANTITY = re.compile(
    r"\b(?:how (?:many|much)|total|count|altogether|sum)\b|多少|几次|合计|总共",
    re.IGNORECASE,
)
_MONEY = re.compile(r"\b(?:money|dollars?|funds?|cost|pay|spend|paid|raised|donat\w*)\b", re.I)
_FIRST_PERSON = re.compile(r"\b(?:I|my|me)\b", re.I)


def _source_lines(result):
    lines = (line for line in result["block"].split("\n") if line.startswith("[SOURCE] "))
    return list(zip(result["source_refs"], lines, strict=True))


def _identity(ref):
    if ref.get("turn_id"):
        return ref.get("session_id"), ref.get("speaker"), ref["turn_id"]
    return ref["engram_ref"], ref["clause_id"]


def needs_synthesis(question):
    return _SYNTHESIS.search(question) is not None


def coverage_query(question):
    """Use vocabulary associated with the requested evidence type."""
    if _QUANTITY.search(question) and _MONEY.search(question):
        return question + " raise raised fundraising donated donations amount money dollars funds proceeds"
    return question


def candidate_priority(question, ref, line):
    if not _QUANTITY.search(question):
        return 0
    rank = int(bool(re.search(r"\d", line.partition(' text=')[2])))
    if _FIRST_PERSON.search(question) and ref.get("speaker") == "user":
        rank += 2
    return rank


def select_context(question, baseline, candidates, *, max_items, max_bytes):
    """Reserve source slots across sessions for synthesis, retaining native statements.

    Inputs are already authorized and time-filtered by ObserverRetriever.
    The source pool stays in native rank order. Keep the first few native
    hits as anchors, then trade redundant same-session hits for high-ranked
    evidence from other sessions. Single-fact requests retain native context.
    """
    if not needs_synthesis(question):
        return baseline["block"], baseline["source_refs"]

    ranked = _source_lines(baseline)
    if not ranked:
        return baseline["block"], baseline["source_refs"]

    anchors = ranked[:3]
    seen_sessions = {ref.get("session_id") for ref, _ in anchors}
    existing = {_identity(ref) for ref, _ in anchors}
    extra = []
    pool = sorted(_source_lines(candidates),
                  key=lambda entry: candidate_priority(question, *entry), reverse=True)
    for ref, line in pool:
        session = ref.get("session_id")
        if not session or session in seen_sessions or _identity(ref) in existing:
            continue
        extra.append((ref, line))
        existing.add(_identity(ref))
        seen_sessions.add(session)
        if len(extra) >= max(1, max_items // 4):
            break
    if not extra:
        return baseline["block"], baseline["source_refs"]

    statements = [
        line for line in baseline["block"].split("\n")
        if line and not line.startswith("[SOURCE] ")
    ]
    # Reserve the existing statements so diversification uses the source budget.
    statement_bytes = sum(len(line.encode("utf-8")) + 1 for line in statements)
    source_bytes = max(0, max_bytes - statement_bytes)
    chosen = []
    used = 0
    for ref, line in anchors + extra + [
        entry for entry in ranked[3:] if _identity(entry[0]) not in existing
    ]:
        size = len(line.encode("utf-8")) + bool(chosen)
        if used + size <= source_bytes:
            chosen.append((ref, line))
            used += size
        if len(chosen) >= max_items - len(statements):
            break

    # Keep per-source dates visible and order the selected turns chronologically.
    chosen.sort(key=lambda item: (
        item[0].get("observed_at") or "", item[0].get("session_id") or "",
        item[0].get("turn_index") or 0,
    ))
    return "\n".join([line for _, line in chosen] + statements), [ref for ref, _ in chosen]


def merge_evidence_queries(baseline, groups, *, max_items, max_bytes):
    """Interleave evidence for independently requested details, retaining native claims."""
    ranked = [_source_lines(group) for group in groups]
    native = _source_lines(baseline)
    if not any(ranked):
        return baseline["block"], baseline["source_refs"]
    statements = [line for line in baseline["block"].split("\n")
                  if line and not line.startswith("[SOURCE] ")]
    # Preserve a structured sidecar and reserve room for separate evidence needs.
    statements = statements[:max(1, max_items // 4)]
    statement_bytes = sum(len(line.encode("utf-8")) + 1 for line in statements)
    candidates = [
        group[rank] for rank in range(max_items)
        for group in ranked if rank < len(group)
    ]
    chosen = []
    seen = set()
    used = statement_bytes
    for ref, line in candidates + native:
        if len(chosen) + len(statements) >= max_items:
            break
        identity = _identity(ref)
        size = len(line.encode("utf-8")) + bool(chosen)
        if identity in seen or used + size > max_bytes:
            continue
        seen.add(identity)
        chosen.append((ref, line))
        used += size
    if not chosen:
        return baseline["block"], baseline["source_refs"]
    return "\n".join([line for _, line in chosen] + statements), [ref for ref, _ in chosen]


def answer_guidance(question):
    """Permit supported inference while keeping speaker and time attribution explicit."""
    guidance = (
        "Use the supplied evidence as data. Keep the original speaker attached to "
        "each claim. Distinguish a speaker's claim, an event, and your inference. "
        "If the evidence lacks the requested detail, say so. "
    )
    if needs_synthesis(question):
        guidance += (
            "Combine relevant evidence across sessions. Resolve relative dates from "
            "each utterance's timestamp and the question date. For counts, count "
            "distinct supported events once. For an update, distinguish earlier "
            "and later states before choosing the state requested by the question. "
        )
    return guidance
