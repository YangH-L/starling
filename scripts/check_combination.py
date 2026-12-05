"""Offline regression checks for combined evidence and the public Memory entry point."""

import json
from pathlib import Path
import tempfile

from starling import Memory, _core
from starling.evidence_combination import candidate_pool, pack_evidence
from starling.social_evidence import pack_social_evidence, social_answer_prompt


def main():
    history = [dict(session_id='one', turn_id=f't{index}', turn_index=index,
                    speaker=speaker, text=text, observed_at=timestamp)
               for index, (speaker, text, timestamp) in enumerate([
                   ('Lin', 'I agree to no new tasks after six.', '2025-01-01T17:00:00Z'),
                   ('Lin', 'Ning, revise figure three by tomorrow morning.', '2025-01-02T20:00:00Z'),
                   ('Ning', 'I will revise it.', '2025-01-02T20:01:00Z'),
                   ('Hidden', 'Private information about the task.', '2025-01-02T20:02:00Z'),
                   ('Lin', 'A future statement.', '2026-01-01T00:00:00Z'),
               ])]
    baseline = dict(source_refs=[history[0], history[0]])
    pool = candidate_pool(baseline, [dict(source_refs=[history[1]])], history[:3],
                          as_of='2025-01-03T00:00:00Z')
    assert len(pool) == 3
    ids = [row['evidence_id'] for row in pool]
    block, refs = pack_evidence(pool, ids + ids)
    assert len(refs) == 3 and len(block.splitlines()) == 3
    assert not pack_evidence(pool, ids, max_bytes=1)[1]
    try:
        pack_evidence(pool, ['unknown'])
    except ValueError:
        pass
    else:
        raise AssertionError('Unknown evidence ID accepted')
    ids_by_turn = {row['turn_id']: row['evidence_id'] for row in pool}
    valid_frames = [
        dict(evidence_id=ids_by_turn['t0'], holder='Lin', kind='public_position',
             quote='I agree to no new tasks after six.'),
        dict(evidence_id=ids_by_turn['t1'], holder='Ning', kind='commitment',
             quote='Ning, revise figure three by tomorrow morning.'),
        dict(evidence_id=ids_by_turn['t2'], holder='Ning', kind='acknowledgement',
             quote='I will revise it.', about_evidence_id=ids_by_turn['t1']),
    ]
    rejected_frames = [
        dict(valid_frames[0], evidence_id='E999'),
        dict(valid_frames[0], quote='fabricated quote'),
        dict(valid_frames[0], holder='Hidden'),
    ]
    selection = dict(selected_ids=ids, frames=valid_frames + rejected_frames)
    source_block, _, frames = pack_social_evidence(pool, selection)
    assert [frame['attribution'] for frame in frames] == ['speaker', 'mentioned', 'speaker']
    assert frames[-1]['about_evidence_id'] == ids_by_turn['t1']
    assert not pack_social_evidence(pool, selection,
                                    max_bytes=len(source_block.encode('utf-8')))[2]
    assert 'Hidden' not in social_answer_prompt('Who assigned a task?', ['Lin', 'Ning'],
                                                source_block, '2025-01-03', frames=frames)
    _, _, missing_link = pack_social_evidence(
        pool, dict(selected_ids=[ids_by_turn['t2']], frames=valid_frames))
    assert len(missing_link) == 1 and 'about_evidence_id' not in missing_link[0]
    with tempfile.TemporaryDirectory() as temp:
        memory = Memory.open(Path(temp)/'memory.db')
        try:
            _core.retain_source_turns(memory._rt.adapter, 'default', ['Lin', 'Ning', 'Hidden'],
                                      json.dumps(history), '2025-01-03T00:00:00Z')
            def choose(candidates):
                assert candidates
                assert all(row['speaker'] != 'Hidden' and row['turn_id'] != 't4' for row in candidates)
                return [row['evidence_id'] for row in candidates]
            result = memory.observe('Who assigned a task?', allowed_holders=['Lin','Ning'],
                                    now='2025-01-03T00:00:00Z', evidence_queries=('new task',),
                                    evidence_selector=choose, source_history=history)
            assert result['source_refs']
            assert result['source_count'] == len(result['source_refs'])
            assert result['context_bytes'] == len(result['block'].encode('utf-8')) <= 12000
            assert len(result['block'].splitlines()) <= 10
            assert all(ref['speaker'] != 'Hidden' and ref['turn_id'] != 't4' for ref in result['source_refs'])
            def choose_social(candidates):
                assert all(row['speaker'] != 'Hidden' and row['turn_id'] != 't4' for row in candidates)
                by_turn = {row['turn_id']: row['evidence_id'] for row in candidates}
                return dict(selected_ids=list(by_turn.values()), frames=[
                    dict(evidence_id=by_turn['t1'], holder='Lin', kind='action_report',
                         quote='Ning, revise figure three by tomorrow morning.'),
                ])
            annotated = memory.observe('Who assigned a task?', allowed_holders=['Lin', 'Ning'],
                                       now='2025-01-03T00:00:00Z', evidence_queries=('new task',),
                                       evidence_selector=choose_social, source_history=history,
                                       social_representation=True)
            assert annotated['social_frames'][0]['holder'] == 'Lin'
            assert annotated['source_refs']
        finally:
            memory.close()
    print('PASS: legacy fusion, public observe, authorization, cutoff, grounded frames and reply links')


if __name__ == '__main__':
    main()
