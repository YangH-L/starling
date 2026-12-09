"""Thin Python wrapper over C++ source-grounded social evidence framing primitives."""

from __future__ import annotations

import json

from starling import _core

SPEECH_ACTS = (
    "public_position",
    "personal_preference",
    "belief",
    "commitment",
    "action_report",
    "group_norm",
    "acknowledgement",
)


def option_holders(options, allowed_holders):
    """Match known speakers against the visible options, including pairs."""
    return _core.social_option_holders(
        json.dumps(list(options), ensure_ascii=False),
        list(allowed_holders),
    )


def social_selection_prompt(question, options, candidates):
    return _core.social_selection_prompt(
        question,
        json.dumps(list(options), ensure_ascii=False),
        json.dumps(list(candidates), ensure_ascii=False),
    )


def pack_social_evidence(candidates, selection, *, max_items=10, max_bytes=12000):
    """Pack the inherited source block and fit annotations in its remaining byte budget."""
    if not isinstance(selection, dict) or not isinstance(selection.get("frames"), list):
        raise ValueError("Expected selected_ids and frames")
    out = json.loads(
        _core.pack_social_evidence(
            json.dumps(list(candidates), ensure_ascii=False),
            json.dumps(selection, ensure_ascii=False),
            max_items,
            max_bytes,
        )
    )
    return out["block"], out["refs"], out["frames"]


def social_answer_prompt(question, options, block, as_of, instruction="", *, frames):
    return _core.social_answer_prompt(
        question,
        json.dumps(list(options), ensure_ascii=False),
        block,
        as_of,
        instruction,
        json.dumps(list(frames), ensure_ascii=False),
    )
