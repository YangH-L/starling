#!/usr/bin/env python3
"""Offline data/measurement adapter. All routing, typing and sampling run in C++."""
import sys
def offline_audit(event,args):
 if event in ('socket.connect','socket.bind','socket.getaddrinfo'):
  raise RuntimeError("offline evaluation forbids network")
sys.addaudithook(offline_audit)
import array,collections,gzip,hashlib,importlib.util,json,math,re,sqlite3,subprocess,sys,time
from pathlib import Path
W=Path('/home/vm/starling/m123-algos-20261115')
S=W/'source'
R=W/'results'
EXE=Path(sys.argv[2]) if len(sys.argv)>2 else S/'build-linux/starling_m123_offline'
sys.path.insert(0,str(S/'scripts'))
import m123_baseline as base
def dump(p,o):p.write_text(json.dumps(o,ensure_ascii=False,indent=2))
def native(mode,inp,out,extra=()):
 subprocess.run([str(EXE),mode,str(inp),str(out),*map(str,extra)],check=True)
 return json.loads(out.read_text())
def source_payload(payload):
 if isinstance(payload,bytes):payload=payload.decode()
 texts=[]
 for line in (payload or '').splitlines():
  if line.startswith('@starling/source-turn'):
   texts.append(json.loads(line.split(' ',1)[1])['text'])
 return '\n'.join(texts) if texts else (payload or '')
def m2():
 samples=[json.loads(x) for x in (W/'inputs/d9_sample_60.jsonl').read_text().splitlines()]
 inputs=[]
 anchor_counts=collections.Counter()
 for g in samples:
  path=W/'ro_dbs'/('conv'+g['conversation_id']+'.db')
  c=sqlite3.connect(f'file:{path}?mode=ro',uri=True)
  obs=[]
  for s in g['statements']:
   actual=c.execute('SELECT object_value,observed_at,polarity FROM statements WHERE tenant_id=? AND id=?',
                    ('default',s['stmt_id'])).fetchone()
   payload=c.execute('SELECT payload_inline,source_item_id FROM engrams WHERE tenant_id=? AND id=?',('default',s['engram_ref'])).fetchone()
   assert actual and actual[0]==s['object_value'] and payload
   anchor=c.execute("SELECT max(observed_at) FROM source_unit_meta WHERE tenant_id=? AND engram_ref=? AND provenance='source_time'",('default',s['engram_ref'])).fetchone()[0]
   anchor_kind='source_unit_meta' if anchor else 'verified_sample_batch_date'
   if not anchor:
    match=re.match(r'^beam\d+-b(\d+)-c(\d+)-',payload[1] or '')
    assert match and int(match.group(1))==s['batch'] and int(match.group(2))==s['chunk']
    anchor=s['batch_date']
    assert re.fullmatch(r'20\d{2}-\d{2}-\d{2}',anchor), 'verified source batch date required'
   anchor_counts[anchor_kind]+=1
   obs.append(dict(id=s['stmt_id'],tenant='default',holder=g['holder_id'],subject=g['subject_id'],
    predicate=g['predicate'],value=actual[0],engram=s['engram_ref'],text=source_payload(payload[0]),
    observed_at=anchor,observed_at_provenance=anchor_kind,polarity=actual[2]))
  c.close()
  inputs.append({'group_id':g['group_id'],'observations':obs})
 dump(R/'m2_native_input.json',inputs)
 predictions=native('m2',R/'m2_native_input.json',R/'m2_native_predictions.json')
 tp=fp=fn=tn=0
 details=[]
 for g,p in zip(samples,predictions):
  assert p['group_id']==g['group_id']
  truth=g['category']=='functional_update'
  pred=bool(p['edges'])
  tp+=truth and pred;fp+=(not truth) and pred
  fn+=truth and not pred;tn+=(not truth) and not pred
  details.append({**p,'category':g['category'],'subtype':g['subtype'],'positive':truth,'predicted':pred})
 summary=dict(n=60,time_anchor_sources=dict(anchor_counts),truth_functional=11,truth_false_chains=49,tp=tp,fp=fp,fn=fn,tn=tn,
   precision=tp/(tp+fp) if tp+fp else None,recall=tp/(tp+fn),false_chain_interception=tn/(tn+fp),
   metric_unit='group with >=1 emitted directed edge; direction sentinels reported separately')
 typing={'tp':0,'fp':0,'fn':0,'tn':0}
 for g,p in zip(samples,predictions):
  truth=g['category']=='functional_update';pred=p['functional']
  typing['tp']+=bool(truth and pred);typing['fp']+=bool(not truth and pred)
  typing['fn']+=bool(truth and not pred);typing['tn']+=bool(not truth and not pred)
 typing['precision']=typing['tp']/(typing['tp']+typing['fp']) if typing['tp']+typing['fp'] else None
 typing['recall']=typing['tp']/(typing['tp']+typing['fn'])
 summary['slot_typing_before_direction_guard']=typing

 runtime=next(p for p in predictions if p['group_id']=='conv3_g0058')
 rgroup=next(g for g in samples if g['group_id']=='conv3_g0058')
 idval={s['stmt_id']:s['object_value'] for s in rgroup['statements']}
 summary['runtime_direction_correct']=any(idval[e['newer']]=='4 minute' and idval[e['older']]=='12 minute' for e in runtime['edges'])
 collision=next(p for p in predictions if p['group_id']=='conv1_g0067')
 cgroup=next(g for g in samples if g['group_id']=='conv1_g0067')
 reset_ids={s['stmt_id'] for s in cgroup['statements'] if s['object_value']=='15 minute'}
 summary['password_reset_collision_blocked']=all(e['newer'] not in reset_ids and e['older'] not in reset_ids for e in collision['edges'])
 dump(R/'m2_metrics.json',summary);dump(R/'m2_audit.json',details)
 print('M2',json.dumps(summary),flush=True)
def m1_prepare():
 while not (W/'results/copy_complete.json').exists():
  time.sleep(2)
 convs=json.loads((W/'inputs/beam1m.json').read_text())
 with gzip.open(base.B0_ARCHIVE_PATH,'rt') as f:archive={r['key']:r for r in map(json.loads,f)}
 ref_b0={r['key']:r for r in map(json.loads,(base.REF_A2V2_DIR/'B0.jsonl').read_text().splitlines())}
 ref_a1={r['key']:r for r in map(json.loads,(base.REF_A2V2_DIR/'diagnostic_A1.jsonl').read_text().splitlines())}
 cache=sqlite3.connect(base.EMBED_CACHE_URI,uri=True)
 requests=[];labels=[];contexts=[]
 b0_rows=[];a1_rows=[]
 for conv in convs:
  cid=conv['conversation_id'];lib=base.ReadOnlyLibrary(cid)
  items,_,_=base.iter_questions(conv)
  for meta,tsmap,originals in items:
   key=meta['key'];ba=archive[key]
   scores=base.cosine_scores(lib.matrix,base.query_embedding(meta['question'],cache))
   rank=base.cpp_rank(scores)
   statements=[x for x in ba['context_pack'].splitlines() if any(x.startswith('['+tag+']') for tag in base.LABELS)]
   fixed=sum(len(x.encode())+1 for x in statements)-1
   assert fixed>0
   ranked=sorted(rank[:200],key=lambda i:(-scores[i],lib.rows[i]['identity']))
   candidates=[];truth=[];lines=[]
   for i in ranked:
    row=lib.rows[i];ts=row['observed_at'];tid=None
    if ts in tsmap:
     tid=tsmap[ts];oid,original=originals[ts];assert tid==oid
     if base.coverage(row['text'],row['text'],original)*5<len(original)*4:tid=None
    candidates.append(dict(score=scores[i],session=row['session_id'] or row['engram_ref'],bytes=row['line_bytes']+1))
    truth.append(tid);lines.append(row['rendered_line'])
   req=dict(question=meta['question'],fixed_bytes=fixed,candidates=candidates)
   requests.append(req)
   lab=dict(meta=meta,turn_ids=truth)
   labels.append(lab);contexts.append(dict(statements=statements,lines=lines))
   def baseline(indices,cap,reference):
    used=fixed+1;sel=[]
    for i in indices:
     row=lib.rows[i];cost=row['line_bytes']+1
     if used+cost>cap:continue
     used+=cost;sel.append(row)
    pack='\n'.join(statements+[r['rendered_line'] for r in sel])
    strict={tsmap[r['observed_at']] for r in sel if r['observed_at'] in tsmap}
    gold=set(meta['gold_ids']);gu=set(meta['gold_user_ids'])
    rec={**meta,'gold':len(gold),'gold_user':len(gu),'hit':len(gold&strict),'hit_user':len(gu&strict),
      'source_lines':len(sel),'context_bytes':len(pack.encode()),'new_evidence':0,'recalled_turn_ids':sorted(strict)}
    assert rec['context_bytes']==used-1==reference['context_bytes']
    assert hashlib.sha256(pack.encode()).hexdigest()==reference['context_sha256'],key
    assert rec['hit']==reference['hit'],key
    return rec
   c30=sorted(rank[:30],key=lambda i:(-scores[i],lib.rows[i]['identity']))
   b0_rows.append(baseline(c30,32000,ref_b0[key]))
   is_sum=any(m in meta['question'].translate(base.ASCII_LOWER) for m in base.MARKERS)
   ca=sorted(rank[:100],key=lambda i:(-scores[i],lib.rows[i]['identity'])) if is_sum else c30
   ar=baseline(ca,128000 if is_sum else 32000,ref_a1[key])
   ar['new_evidence']=len((set(ar['recalled_turn_ids']) & set(meta['gold_ids']))-set(b0_rows[-1]['recalled_turn_ids']))
   a1_rows.append(ar)
  print('M1 candidates conv'+str(cid)+' complete',flush=True)
 cache.close()
 assert len(requests)==625 and len({x['meta']['conversation_id'] for x in labels})==35
 dump(R/'m1_native_input.json',dict(requests=requests,budgets={'B0':sum(x['context_bytes'] for x in b0_rows),'A1':sum(x['context_bytes'] for x in a1_rows)}))
 dump(R/'m1_labels.json',labels);dump(R/'m1_render_inputs.json',contexts)
 dump(R/'m1_baseline_rows.json',dict(B0=b0_rows,A1=a1_rows))
def iter_json_array(path,chunk_size=1048576):
 decoder=json.JSONDecoder()
 with path.open(encoding='utf8') as f:
  buf=f.read(chunk_size).lstrip()
  while not buf:
   more=f.read(chunk_size)
   if not more:raise ValueError('missing JSON array')
   buf+=more;buf=buf.lstrip()
  if not buf.startswith('['):raise ValueError('expected JSON array')
  buf=buf[1:]
  need_separator=False
  seen=False
  while True:
   buf=buf.lstrip()
   if not buf:
    buf=f.read(chunk_size)
    if not buf:raise ValueError('unterminated JSON array')
    continue
   if buf.startswith(']'):
    if seen and not need_separator:raise ValueError('trailing array separator')
    if (buf[1:]+f.read()).strip():raise ValueError('trailing JSON data')
    return
   if need_separator:
    if not buf.startswith(','):raise ValueError('missing array separator')
    buf=buf[1:];need_separator=False
    continue
   try:obj,end=decoder.raw_decode(buf)
   except json.JSONDecodeError:
    more=f.read(chunk_size)
    if not more:raise
    buf+=more
    continue
   # An incomplete numeric scalar can decode a valid prefix; contexts are
   # objects, so make the shape contract explicit.
   if not isinstance(obj,dict):raise ValueError('expected context object')
   yield obj
   seen=True
   buf=buf[end:];need_separator=True

def m1_score():
 inputs=json.loads((R/'m1_native_input.json').read_text())
 labels=json.loads((R/'m1_labels.json').read_text())
 baselines=json.loads((R/'m1_baseline_rows.json').read_text())
 outputs=native('m1',R/'m1_native_input.json',R/'m1_native_output.json')
 boots={k:base.PairedBootstrap(v) for k,v in baselines.items()}
 result={'n':625,'clusters':35,'bootstrap_replicates':10000,'bootstrap_seed':20261106,
  'baseline_context_sha_matches':{'B0':625,'A1':625},'native_router_has_gold_input':False,'arms':{}}
 for name,arm in outputs.items():
  assert len(arm)==len(labels)==625
  records=[];usedtotal=0
  with gzip.open(R/('M1_'+name+'_contexts.jsonl.gz'),'wt',encoding='utf8') as cf:
   for req,lab,ctx,sel,b0 in zip(inputs['requests'],labels,iter_json_array(R/'m1_render_inputs.json'),arm,baselines['B0']):
    pack='\n'.join(ctx['statements']+[ctx['lines'][i] for i in sel['selected']])
    used=len(pack.encode());assert used==sel['bytes']<=sel['budget'] and sel['budget']>=26000
    assert used==req['fixed_bytes']+sum(req['candidates'][i]['bytes'] for i in sel['selected'])
    seen={lab['turn_ids'][i] for i in sel['selected'] if lab['turn_ids'][i] is not None}
    meta=lab['meta'];g=set(meta['gold_ids']);gu=set(meta['gold_user_ids'])
    rec={**meta,'gold':len(g),'gold_user':len(gu),'hit':len(g&seen),'hit_user':len(gu&seen),
       'source_lines':len(sel['selected']),'context_bytes':used,'new_evidence':len((g&seen)-set(b0['recalled_turn_ids']))}
    records.append(rec);usedtotal+=used
    cf.write(json.dumps(dict(key=meta['key'],context_sha256=hashlib.sha256(pack.encode()).hexdigest(),context_pack=pack),ensure_ascii=False)+'\n')
  assert len(records)==625
  assert usedtotal<=inputs['budgets'][name]
  result['arms'][name]={'total_bytes':usedtotal,'ceiling_bytes':inputs['budgets'][name],
    'min_cap':min(s['budget'] for s in arm),'max_cap':max(s['budget'] for s in arm),
    'vs_B0':boots['B0'].compare(records),'vs_A1':boots['A1'].compare(records)}
  dump(R/('m1_'+name+'_rows.json'),records)
 dump(R/'m1_metrics.json',result)
 print('M1 results',json.dumps({k:{'bytes':v['total_bytes'],'macro':v['vs_B0']['macro']['recall']} for k,v in result['arms'].items()}),flush=True)
def gini(x):
 n=len(x);s=sum(x)
 return sum(abs(a-b) for a in x for b in x)/(2*n*s) if s else 0
def m3():
 libs=native('m3',W/'ro_dbs',R/'m3_native_by_library.json',[S/'migrations/0039_m123_algorithms.sql'])
 summary={'libraries':35,'quota':sum(r['quota'] for r in libs),'arms':{}}
 for name in ['actual','HB1_native','M3_native']:
  counts=[0]*10;pop=[0]*10
  for r in libs:
   d=r['actual'] if name=='actual' else r['arms'][name]
   counts=[a+b for a,b in zip(counts,d['counts'])];pop=[a+b for a,b in zip(pop,d['population'])]
  total=sum(counts)
  summary['arms'][name]=dict(counts=counts,population=pop,rowid_count_gini=gini(counts),
    rowid_coverage_gini=gini([a/b for a,b in zip(counts,pop)]),front30=sum(counts[:3])/total,
    middle40=sum(counts[3:7])/total,tail30=sum(counts[7:])/total)
 summary['all_libraries_tail_deciles_nonzero']=all(all(x>0 for x in r['arms']['M3_native']['counts'][7:]) for r in libs)
 summary['remaining_volatile_last_replayed_all_null']=all(r['arms']['M3_native']['remaining_volatile_replayed']==0 for r in libs)
 assert summary['arms']['M3_native']['rowid_count_gini']<.05
 assert summary['all_libraries_tail_deciles_nonzero']
 # Reproduce the diagnostic's right-closed batch/rank bins independently of
 # the scheduler's SQLite NTILE definition. Selected rows still come from C++.
 conv_batches={str(c['conversation_id']):len(c['batches']) for c in iter_json_array(W/'inputs/beam1m.json',8*1048576)}
 position={name:{'batch_counts':[0]*10,'rowid_counts':[0]*10,'batch_population':[0]*10,'rowid_population':[0]*10}
           for name in ['actual','HB1_native','M3_native']}
 def decile(pos):return max(0,min(9,int(math.ceil(pos*10-1e-12))-1))
 for lib in libs:
  cid=str(lib['conversation_id'])
  conn=sqlite3.connect(f"file:{W/'ro_dbs'/('conv'+cid+'.db')}?mode=ro",uri=True)
  eng={}
  for eid,sid in conn.execute('SELECT id,source_item_id FROM engrams'):
   match=re.match(r'^beam\d+-b(\d+)-c(\d+)-',sid or '')
   if match:eng[eid]=int(match.group(1))
  rows=conn.execute('SELECT rowid,evidence_json FROM statements ORDER BY rowid').fetchall()
  conn.close()
  selected={name:set((lib['actual'] if name=='actual' else lib['arms'][name])['selected_rowids'])
            for name in position}
  for rank,(rid,evidence) in enumerate(rows,1):
   ev=json.loads(evidence)[0]
   ref=ev.get('engram_ref',ev.get('engram_id'))
   assert ref in eng
   bd=decile((eng[ref]+1)/conv_batches[cid]);rd=decile(rank/len(rows))
   for name,p in position.items():
    p['batch_population'][bd]+=1;p['rowid_population'][rd]+=1
    if rid in selected[name]:p['batch_counts'][bd]+=1;p['rowid_counts'][rd]+=1
 for name,p in position.items():
  p['batch_count_gini']=gini(p['batch_counts']);p['rowid_count_gini']=gini(p['rowid_counts'])
  p['batch_front30']=sum(p['batch_counts'][:3])/sum(p['batch_counts'])
  p['batch_tail30']=sum(p['batch_counts'][7:])/sum(p['batch_counts'])
 summary['diagnostic_right_closed_positions']=position
 assert sum(position['actual']['batch_counts'][:3])==2041
 assert position['M3_native']['rowid_count_gini']<.05

 dump(R/'m3_metrics.json',summary)
 print('M3',json.dumps(summary),flush=True)
if __name__=='__main__':
 mode=sys.argv[1]
 {'m1_prepare':m1_prepare,'m1_score':m1_score,'m2':m2,'m3':m3}[mode]()
