"""Thin Python wrapper over C++ evidence combination primitives."""

from __future__ import annotations

import json

from starling import _core


def candidate_pool(baseline, groups, history, *, as_of, limit=48, speaker_groups=()):
    """Retain native hits and supplement them with query hits and adjacent turns."""
    return json.loads(
        _core.evidence_candidate_pool(
            json.dumps(baseline, ensure_ascii=False),
            json.dumps(list(groups), ensure_ascii=False),
            json.dumps(list(history), ensure_ascii=False),
            as_of,
            limit,
            json.dumps(list(speaker_groups), ensure_ascii=False),
        )
    )


def selection_prompt(question, options, candidates):
    return _core.evidence_selection_prompt(
        question,
        json.dumps(list(options), ensure_ascii=False),
        json.dumps(list(candidates), ensure_ascii=False),
    )


def pack_evidence(candidates, selected_ids, *, max_items=10, max_bytes=12000):
    """Only emit original complete turns; references always match the rendered block."""
    if not isinstance(selected_ids, list):
        raise ValueError("Selector returned invalid evidence IDs")
    out = json.loads(
        _core.pack_evidence(
            json.dumps(list(candidates), ensure_ascii=False),
            json.dumps(selected_ids, ensure_ascii=False),
            max_items,
            max_bytes,
        )
    )
    return out["block"], out["refs"]


def combination_prompt(question, options, block, as_of, instruction=""):
    return _core.evidence_combination_prompt(
        question,
        json.dumps(list(options), ensure_ascii=False),
        block,
        as_of,
        instruction,
    )
