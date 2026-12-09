from starling.evidence_coverage import coverage_query, merge_evidence_queries, select_context


def turn(session, number, speaker, text):
    ref = {
        "engram_ref": session,
        "clause_id": str(number),
        "session_id": session,
        "turn_id": f"{session}:{number}",
        "observed_at": "2025-01-01T00:00:00Z",
        "turn_index": number,
        "speaker": speaker,
    }
    return ref, f'[SOURCE] {{}} text="{text}"'


def context(rows, statement=None):
    lines = [line for _, line in rows]
    if statement:
        lines.append(statement)
    return {"block": "\n".join(lines), "source_refs": [ref for ref, _ in rows]}


def test_amount_question_prioritizes_distinct_first_person_evidence():
    anchors = [turn("a", n, "user", "I raised 10 dollars.") for n in range(3)]
    native = context(anchors + [turn("a", 3, "assistant", "How to organize events")],
                     "[FACT] an existing statement")
    options = context(anchors + [
        turn("b", 0, "assistant", "A 100 dollar budget is useful."),
        turn("c", 0, "user", "I raised 20 dollars."),
    ])
    question = "How much money did I raise in total?"
    assert "fundraising" in coverage_query(question)
    block, refs = select_context(question, native, options, max_items=5, max_bytes=256)
    assert {ref["session_id"] for ref in refs} == {"a", "c"}
    assert block.endswith("[FACT] an existing statement")
    assert len(block.encode("utf-8")) <= 256
    assert len(refs) + 1 <= 5


def test_single_fact_keeps_native_context():
    native = context([turn("a", 0, "user", "I moved to Oslo.")])
    question = "Where do I live?"
    assert coverage_query(question) == question
    assert select_context(question, native, context([]), max_items=5, max_bytes=256) == (
        native["block"], native["source_refs"],
    )


def test_evidence_queries_interleave_distinct_turns_within_budget():
    shared = turn("a", 0, "user", "departure")
    time = turn("a", 1, "user", "start time")
    duration = turn("b", 0, "user", "travel duration")
    native = context([shared, time], "[FACT] prior statement")
    block, refs = merge_evidence_queries(
        native, [context([shared, time]), context([shared, duration])],
        max_items=4, max_bytes=160,
    )
    assert [ref["turn_id"] for ref in refs] == ["a:0", "a:1", "b:0"]
    assert block.endswith("[FACT] prior statement")
    assert len(block.encode("utf-8")) <= 160


def test_empty_evidence_queries_keep_all_native_statements():
    native = context([turn("a", 0, "user", "I moved to Oslo.")],
                     "[FACT] first\n[FACT] second")
    assert merge_evidence_queries(native, [context([])], max_items=5, max_bytes=256) == (
        native["block"], native["source_refs"],
    )


def test_combination_social_framing_and_memory_observe(tmp_path):
    import json
    import pytest
    from starling import Memory, _core
    from starling.evidence_combination import candidate_pool, pack_evidence
    from starling.social_evidence import option_holders, pack_social_evidence, social_answer_prompt

    history = [
        dict(
            session_id="one",
            turn_id=f"t{index}",
            turn_index=index,
            speaker=speaker,
            text=text,
            observed_at=timestamp,
        )
        for index, (speaker, text, timestamp) in enumerate([
            ("Lin", "I agree to no new tasks after six.", "2025-01-01T17:00:00Z"),
            ("Lin", "Ning, revise figure three by tomorrow morning.", "2025-01-02T20:00:00Z"),
            ("Ning", "I will revise it.", "2025-01-02T20:01:00Z"),
            ("Hidden", "Private information about the task.", "2025-01-02T20:02:00Z"),
            ("Lin", "A future statement.", "2026-01-01T00:00:00Z"),
        ])
    ]
    baseline = dict(source_refs=[history[0], history[0]])
    pool = candidate_pool(
        baseline, [dict(source_refs=[history[1]])], history[:3], as_of="2025-01-03T00:00:00Z"
    )
    assert len(pool) == 3
    ids = [row["evidence_id"] for row in pool]
    block, refs = pack_evidence(pool, ids + ids)
    assert len(refs) == 3 and len(block.splitlines()) == 3
    assert not pack_evidence(pool, ids, max_bytes=1)[1]
    with pytest.raises(ValueError):
        pack_evidence(pool, ["unknown"])

    assert option_holders(["Lin and Ning", "Ning"], ["Lin", "Ning", "Hidden"]) == ["Ning", "Lin"]
    ids_by_turn = {row["turn_id"]: row["evidence_id"] for row in pool}
    valid_frames = [
        dict(
            evidence_id=ids_by_turn["t0"],
            holder="Lin",
            kind="public_position",
            quote="I agree to no new tasks after six.",
        ),
        dict(
            evidence_id=ids_by_turn["t1"],
            holder="Ning",
            kind="commitment",
            quote="Ning, revise figure three by tomorrow morning.",
        ),
        dict(
            evidence_id=ids_by_turn["t2"],
            holder="Ning",
            kind="acknowledgement",
            quote="I will revise it.",
            about_evidence_id=ids_by_turn["t1"],
        ),
    ]
    rejected_frames = [
        dict(valid_frames[0], evidence_id="E999"),
        dict(valid_frames[0], quote="fabricated quote"),
        dict(valid_frames[0], holder="Hidden"),
    ]
    selection = dict(selected_ids=ids, frames=valid_frames + rejected_frames)
    source_block, _, frames = pack_social_evidence(pool, selection)
    assert [frame["attribution"] for frame in frames] == ["speaker", "mentioned", "speaker"]
    assert frames[-1]["about_evidence_id"] == ids_by_turn["t1"]
    assert not pack_social_evidence(
        pool, selection, max_bytes=len(source_block.encode("utf-8"))
    )[2]
    assert "Hidden" not in social_answer_prompt(
        "Who assigned a task?", ["Lin", "Ning"], source_block, "2025-01-03", frames=frames
    )

    memory = Memory.open(tmp_path / "memory.db")
    try:
        _core.retain_source_turns(
            memory._rt.adapter,
            "default",
            ["Lin", "Ning", "Hidden"],
            json.dumps(history),
            "2025-01-03T00:00:00Z",
        )

        def choose_social(candidates):
            assert all(row["speaker"] != "Hidden" and row["turn_id"] != "t4" for row in candidates)
            by_turn = {row["turn_id"]: row["evidence_id"] for row in candidates}
            return dict(
                selected_ids=list(by_turn.values()),
                frames=[
                    dict(
                        evidence_id=by_turn["t1"],
                        holder="Lin",
                        kind="action_report",
                        quote="Ning, revise figure three by tomorrow morning.",
                    ),
                ],
            )

        annotated = memory.observe(
            "Who assigned a task?",
            allowed_holders=["Lin", "Ning"],
            now="2025-01-03T00:00:00Z",
            evidence_queries=("new task",),
            evidence_selector=choose_social,
            source_history=history,
            social_representation=True,
        )
        assert annotated["social_frames"][0]["holder"] == "Lin"
        assert annotated["source_refs"]
    finally:
        memory.close()
