#!/usr/bin/env python3
"""
Diagnostic 1 (Left Brain M1): Equal-Mean-Byte Oracle Source Budget Allocation Upper Bound
and Zero-LLM Heuristic Exploration on BEAM-1M (n=625 recallable questions, 35 libraries).
Strictly 0 API / 0 LLM / 0 network calls; reads only isolated DB copies in mode=ro.
"""
import socket
def _no_network(*args, **kwargs):
    raise RuntimeError("Network access is strictly forbidden in zero-API diagnostic.")
socket.socket = _no_network
socket.create_connection = _no_network
socket.getaddrinfo = _no_network

import array, collections, ctypes, datetime, gzip, hashlib, json, math, os, random, re, shutil, sqlite3, sys, time
from pathlib import Path

WORK = Path('/home/vm/starling/m123-algos-20261115')
RO_DBS = WORK / 'ro_dbs'
INPUTS = WORK / 'inputs'
OUT = WORK / 'out'
LIB_DIR = WORK / 'lib'
LIB_DIR.mkdir(parents=True, exist_ok=True)

if not (WORK / 'results/copy_complete.json').exists():
    raise RuntimeError('Complete file snapshot required before native helper load')
for so_name in ('numeric.so','bootstrap.so'):
    if not (LIB_DIR / so_name).is_file():
        raise RuntimeError('Prepared native helper is missing')

LIB_NUM = ctypes.CDLL(str(LIB_DIR / 'numeric.so'))
LIB_NUM.cosine_batch.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_void_p]
LIB_NUM.cpp_rank.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]

LIB_BOOT = ctypes.CDLL(str(LIB_DIR / 'bootstrap.so'))
LIB_BOOT.intervals.argtypes = [ctypes.c_void_p]*5 + [ctypes.c_int]*4 + [ctypes.c_void_p]

ARTIFACT = re.compile(r'\s*->->\s*\d+\s*,\s*\d+\s*$')
SRC_TS = re.compile(r'^\[SOURCE\] \[([0-9T:\-]+Z)\] ', re.M)
MODEL = 'text-embedding-v4'
DIM = 1024
AS_OF = '2099-01-01T00:00:00Z'
LABELS = ('FACT', 'BELIEF', 'HEARSAY', 'TODO', 'CONFLICT', 'COMMON', 'INFERRED')
MARKERS = [
    'summarize','summarise','summary','summaries','recap','overview',
    'give me a rundown','sum up','sum it up','in a nutshell','high-level picture','big picture',
    '总结','概括','概述','汇总','小结','归纳','总览','复盘','梳理一下','回顾一下',
    '總結','匯總','總覽','歸納','復盤','回顧一下'
]
ASCII_LOWER = str.maketrans('ABCDEFGHIJKLMNOPQRSTUVWXYZ', 'abcdefghijklmnopqrstuvwxyz')

ABILITIES_9 = [
    'contradiction_resolution', 'event_ordering', 'information_extraction',
    'instruction_following', 'knowledge_update', 'multi_session_reasoning',
    'preference_following', 'summarization', 'temporal_reasoning'
]
ALL_ABILITIES_10 = ['abstention'] + ABILITIES_9
GROUPS = ABILITIES_9 + ['bin_1', 'bin_2_4', 'bin_5_9', 'bin_10plus', 'small_1_9', 'overall']
METRICS = ['recall', 'user_recall', 'all_hit', 'source_lines', 'context_bytes', 'new_evidence']

WIN_ROOT = Path('/mnt/c/Users/ClaudeVM/Nutstore/1/Nutstore/特别研究助理/知境')
B0_ARCHIVE_PATH = WIN_ROOT / '实验_B0复现_Codex_20261105/results/beam1m_b0_primary.contexts.jsonl.gz'
REF_A2V2_DIR = WIN_ROOT / '实验_A2v2_Codex_20261106/results/confirmation_rerun_20261106'
EMBED_CACHE_URI = 'file:/home/vm/starling/cache/beam_embeddings.sqlite3?mode=ro'

def cosine_scores(matrix: array.array, q: array.array):
    n = len(matrix) // 1024
    out = (ctypes.c_double * n)()
    LIB_NUM.cosine_batch(matrix.buffer_info()[0], q.buffer_info()[0], n, 1024, out)
    return list(out)

def cpp_rank(scores):
    n = len(scores)
    s = (ctypes.c_double * n)(*scores)
    out = (ctypes.c_int * n)()
    LIB_NUM.cpp_rank(s, n, out)
    return list(out)

def query_embedding(text: str, conn_cache: sqlite3.Connection) -> array.array:
    k = hashlib.sha256(json.dumps([MODEL, DIM, text], ensure_ascii=False, separators=(',', ':')).encode()).hexdigest()
    r = conn_cache.execute('SELECT response FROM cache WHERE k=?', (k,)).fetchone()
    if not r:
        raise RuntimeError(f'Embedding cache miss for key={k}; network forbidden')
    v = json.loads(r[0])['data'][0]['embedding']
    assert len(v) == 1024
    return array.array('f', v)

def flat(x):
    if isinstance(x, dict):
        for v in x.values(): yield from flat(v)
    elif isinstance(x, list):
        for v in x: yield from flat(v)
    elif isinstance(x, int):
        yield x

def anchor_date(batch):
    for turn in batch:
        raw = turn.get('time_anchor')
        if raw and raw != 'None':
            return datetime.datetime.strptime(raw, '%B-%d-%Y').replace(tzinfo=datetime.timezone.utc)
    raise ValueError('batch without time anchor')

def iso(dt):
    return dt.strftime('%Y-%m-%dT%H:%M:%SZ')

def turn_maps_and_originals(conv):
    by_id, ts_to_id, orig = {}, {}, {}
    for b_index, batch in enumerate(conv['batches']):
        start = anchor_date(batch)
        n = 0
        for turn in batch:
            text = ARTIFACT.sub('', turn.get('content') or '').strip()
            if not text:
                continue
            ts = iso(start + datetime.timedelta(seconds=n))
            n += 1
            tid = int(turn['id'])
            by_id[tid] = (ts, turn['role'], b_index)
            ts_to_id[ts] = tid
            orig[ts] = (tid, text)
    return by_id, ts_to_id, orig

def iter_questions(conv):
    by_id, ts_to_id, orig = turn_maps_and_originals(conv)
    cid = conv['conversation_id']
    all_probing_counts = collections.Counter()
    recallable_counts = collections.Counter()
    items = []
    for ability in sorted(conv['probing']):
        for q_index, q in enumerate(conv['probing'][ability]):
            all_probing_counts[ability] += 1
            gold = sorted({i for i in flat(q.get('source_chat_ids')) if i in by_id})
            if not gold:
                continue
            recallable_counts[ability] += 1
            meta = dict(
                key=f'{cid}|{ability}|{q_index}',
                ability=ability,
                q_index=q_index,
                conversation_id=cid,
                question=q['question'],
                gold_ids=gold,
                gold_user_ids=[i for i in gold if by_id[i][1] == 'user'],
                batches=len({by_id[i][2] for i in gold}),
            )
            items.append((meta, ts_to_id, orig))
    return items, all_probing_counts, recallable_counts

def normalize(text):
    return ARTIFACT.sub('', text).strip()

def coverage(full, shown, original):
    if normalize(full) != original:
        raise RuntimeError('Source/gold original mismatch')
    if shown == full:
        return len(original)
    pos = full.find(shown)
    if pos < 0:
        raise RuntimeError('Non-contiguous rendered window')
    start = full.find(original)
    if start < 0:
        raise RuntimeError('Original not a continuous source substring')
    return max(0, min(pos + len(shown), start + len(original)) - max(pos, start))

def render_source_line(r):
    return (
        '[SOURCE] '
        + ('[' + r['observed_at'] + '] ' if r['provenance'] != 'ingest_clock' and r['observed_at'] else '')
        + (r['speaker'] + ': ' if r['speaker'] else '')
        + json.dumps(r['text'], ensure_ascii=False, separators=(',', ':'))
    )

class ReadOnlyLibrary:
    def __init__(self, cid):
        db_path = RO_DBS / f'conv{cid}.db'
        assert db_path.exists(), f'Missing isolated DB {db_path}'
        self.conn = sqlite3.connect(f'file:{db_path}?mode=ro', uri=True)
        self.conn.row_factory = sqlite3.Row
        c = self.conn
        vis_rows = c.execute(
            "SELECT engram_id FROM cognizer_presence_log WHERE tenant_id='default' AND cognizer_id='user' AND observed_at<=? "
            "UNION SELECT source_engram_id FROM cognizer_frontier_facts WHERE tenant_id='default' AND cognizer_id='user' AND fact_kind IN ('explicit_told','accessible_source','membership') AND asserted_at<=? AND source_engram_id IS NOT NULL "
            "EXCEPT SELECT source_engram_id FROM cognizer_frontier_facts WHERE tenant_id='default' AND cognizer_id='user' AND fact_kind='explicit_not_told' AND asserted_at<=? AND source_engram_id IS NOT NULL",
            (AS_OF,) * 3
        ).fetchall()
        visible = {r[0] for r in vis_rows}
        rs = c.execute(
            "SELECT m.*, v.index_vector "
            "FROM source_unit_vectors v "
            "JOIN source_unit_meta m USING(tenant_id, engram_ref, clause_id) "
            "JOIN engrams e ON e.tenant_id=v.tenant_id AND e.id=v.engram_ref "
            "WHERE v.tenant_id='default' AND v.status='embedded' AND v.dim=1024 "
            "  AND e.erased_at IS NULL AND e.retention_mode='audit_retain' AND e.payload_inline IS NOT NULL "
            "  AND m.observed_at IS NOT NULL AND m.observed_at<=? AND julianday(e.created_at)<=julianday(?) "
            "ORDER BY v.engram_ref, v.clause_id",
            (AS_OF, AS_OF)
        ).fetchall()
        self.rows = []
        self.matrix = array.array('f')
        payloads = {}
        for row in rs:
            r = dict(row)
            if r['engram_ref'] not in visible or not r['observed_at'] or r['index_vector'] is None or len(r['index_vector']) // 4 != 1024:
                continue
            eng = r['engram_ref']
            if eng not in payloads:
                raw = c.execute("SELECT payload_inline FROM engrams WHERE tenant_id=? AND id=?",('default',eng)).fetchone()[0]
                raw = raw.decode() if isinstance(raw, bytes) else raw
                units = {}
                for ln in raw.split('\n'):
                    ln = ln.removesuffix('\r')
                    if not ln.strip():
                        continue
                    idx = len(units)
                    if ln.startswith('@starling/source-turn-v3 '):
                        txt = json.loads(ln[len('@starling/source-turn-v3 '):])['text']
                    elif ln.startswith('@starling/source-turn '):
                        txt = json.loads(ln.split(' ', 1)[1])['text']
                    else:
                        raise RuntimeError('Unexpected payload version')
                    units['c' + str(idx)] = txt
                payloads[eng] = units
            txt = payloads[eng].get(r['clause_id'])
            if not txt:
                continue
            r['text'] = txt
            r.pop('payload_inline',None)
            blob = r.pop('index_vector')
            r['identity'] = (r['engram_ref'], r['clause_id'])
            r['rendered_line'] = render_source_line(r)
            r['line_bytes'] = len(r['rendered_line'].encode('utf-8'))
            self.rows.append(r)
            self.matrix.frombytes(blob[:4096])
        self.conn.close()

def evidence_bin(g):
    return 'bin_1' if g == 1 else ('bin_2_4' if g <= 4 else ('bin_5_9' if g <= 9 else 'bin_10plus'))

def prepare_stats(rows, clusters):
    n = len(clusters) * len(GROUPS) * 6
    num = array.array('d', [0.0]) * n
    den = array.array('d', [0.0]) * n
    cm = {c: i for i, c in enumerate(clusters)}
    gm = {g: i for i, g in enumerate(GROUPS)}
    for r in rows:
        gs = [r['ability'], evidence_bin(r['gold']), 'overall'] + (['small_1_9'] if r['gold'] <= 9 else [])
        vals = [r['hit'], r['hit_user'], float(r['hit'] == r['gold']), r['source_lines'], r['context_bytes'], r['new_evidence']]
        ds = [r['gold'], r['gold_user'], 1.0, 1.0, 1.0, 1.0]
        for g in gs:
            offset = (cm[r['conversation_id']] * len(GROUPS) + gm[g]) * 6
            for m in range(6):
                num[offset + m] += vals[m]
                den[offset + m] += ds[m]
    return num, den

class PairedBootstrap:
    def __init__(self, base_rows):
        self.base = base_rows
        self.clusters = sorted({r['conversation_id'] for r in base_rows})
        self.bn, self.bd = prepare_stats(base_rows, self.clusters)
        rng = random.Random(20261106)
        self.draws = array.array('i', (rng.randrange(len(self.clusters)) for _ in range(10000 * len(self.clusters))))

    def compare(self, arm_rows):
        assert [r['key'] for r in arm_rows] == [r['key'] for r in self.base]
        an, ad = prepare_stats(arm_rows, self.clusters)
        C = len(self.clusters)
        G = len(GROUPS)
        D = G * 6
        O = (G + 1) * 6
        out = (ctypes.c_double * (O * 5))()
        LIB_BOOT.intervals(
            an.buffer_info()[0], ad.buffer_info()[0],
            self.bn.buffer_info()[0], self.bd.buffer_info()[0],
            self.draws.buffer_info()[0], C, G, 6, 10000, out
        )
        points, bp = [], []
        for d in range(D):
            num_a = sum(an[c * D + d] for c in range(C))
            den_a = sum(ad[c * D + d] for c in range(C))
            num_b = sum(self.bn[c * D + d] for c in range(C))
            den_b = sum(self.bd[c * D + d] for c in range(C))
            points.append(num_a / den_a if den_a else None)
            bp.append(num_b / den_b if den_b else None)
        for m in range(6):
            p = [points[g * 6 + m] for g in range(9)]
            b = [bp[g * 6 + m] for g in range(9)]
            points.append(sum(p) / 9.0 if None not in p else None)
            bp.append(sum(b) / 9.0 if None not in b else None)
        result = {}
        for g, name in enumerate(GROUPS + ['macro']):
            result[name] = {}
            for m, metric in enumerate(METRICS):
                d = g * 6 + m
                scale = 100.0 if m < 3 else 1.0
                vals = [out[d * 5 + i] * scale for i in range(4)]
                vals = [v if math.isfinite(v) else None for v in vals]
                a, b = points[d], bp[d]
                result[name][metric] = {
                    'arm': a,
                    'base': b,
                    'delta_pp' if m < 3 else 'delta': scale * (a - b) if (a is not None and b is not None) else None,
                    'ci95': vals[:2],
                    'ci99': vals[2:],
                    'valid_replicates': int(out[d * 5 + 4]),
                }
        return result
