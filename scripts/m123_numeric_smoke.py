#!/usr/bin/env python3
import faulthandler
faulthandler.enable()
import array,sys
from pathlib import Path
sys.path.insert(0,str(Path(__file__).parent))
import m123_baseline as b
v=array.array('f',[1.0]+[0.0]*1023+[0.0,1.0]+[0.0]*1022)
q=array.array('f',[1.0]+[0.0]*1023)
scores=b.cosine_scores(v,q)
assert abs(scores[0]-1)<1e-6 and abs(scores[1])<1e-6,scores
assert b.cpp_rank([.2,.9])==[1,0]
rows=[dict(key=x,ability=x,conversation_id='smoke',gold=1,gold_user=1,hit=1,hit_user=1,
 source_lines=1,context_bytes=10,new_evidence=0) for x in b.ABILITIES_9]
result=b.PairedBootstrap(rows).compare(rows)
assert result['macro']['recall']['delta_pp']==0
print('PASS: native cosine/rank/bootstrap ABI smoke; no SQLite, no network',flush=True)
