"""Thin Python wrapper over C++ multi-session evidence coverage primitives."""

from __future__ import annotations

import json

from starling import _core


def needs_synthesis(question):
    return _core.evidence_needs_synthesis(question)


def coverage_query(question):
    """Use vocabulary associated with the requested evidence type."""
    return _core.evidence_coverage_query(question)


def candidate_priority(question, ref, line):
    return _core.evidence_candidate_priority(
        question,
        json.dumps(ref, ensure_ascii=False),
        line,
    )


def select_context(question, baseline, candidates, *, max_items, max_bytes):
    """Reserve source slots across sessions for synthesis, retaining native statements."""
    out = json.loads(
        _core.select_evidence_context(
            question,
            json.dumps(baseline, ensure_ascii=False),
            json.dumps(candidates, ensure_ascii=False),
            max_items,
            max_bytes,
        )
    )
    return out["block"], out["refs"]


def merge_evidence_queries(baseline, groups, *, max_items, max_bytes):
    """Interleave evidence for independently requested details, retaining native claims."""
    out = json.loads(
        _core.merge_evidence_queries(
            json.dumps(baseline, ensure_ascii=False),
            json.dumps(list(groups), ensure_ascii=False),
            max_items,
            max_bytes,
        )
    )
    return out["block"], out["refs"]


def answer_guidance(question):
    """Permit supported inference while keeping speaker and time attribution explicit."""
    return _core.evidence_answer_guidance(question)
