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
