#!/usr/bin/env python3
"""Raw read-only file hashing, no SQLite import and no env-file access."""
import hashlib,json,mmap
from pathlib import Path
W=Path('/home/vm/starling/m123-algos-20261115')
reference=json.loads(Path('/home/vm/starling/diag_zero_api_20261115/out/golden_hashes_before.json').read_text())
out={'reference_origin':'today zero-API diagnostic golden_hashes_before.json','files':{},'changed':[]}
for name,expected in reference.items():
 p=Path(name)
 with p.open('rb') as f:
  if p.stat().st_size:
   with mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as view: actual=hashlib.sha256(view).hexdigest()
  else:actual=hashlib.sha256(b'').hexdigest()
 out['files'][name]=actual
 if actual!=expected:out['changed'].append(name)
 print('hashed',p.name,flush=True)
 (W/'results/golden_audit_progress.json').write_text(json.dumps(out,indent=2))
out['files_checked']=len(out['files'])
(W/'results/golden_audit.json').write_text(json.dumps(out,indent=2))
assert not out['changed'],out['changed']
print('GOLDEN_AUDIT_PASS',len(out['files']),flush=True)
