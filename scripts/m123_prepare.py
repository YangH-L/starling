#!/usr/bin/env python3
"""Pure-file golden snapshot, no SQLite imports. Source SHA audit is independent."""
import json,shutil,os
from pathlib import Path
W=Path('/home/vm/starling/m123-algos-20261115')
G=Path('/home/vm/starling/pi_data/golden/beam1m')
for name in ['ro_dbs','inputs','results','logs','lib']: (W/name).mkdir(exist_ok=True)
assert len(list((G/'libs').glob('*.db')))==35
paths=[G/'beam1m.json',*sorted((G/'libs').glob('*.db*'))]
assert all(p.stat().st_size==0 for p in paths if p.name.endswith('-wal'))
reference=Path('/home/vm/starling/diag_zero_api_20261115/out/golden_hashes_before.json')
shutil.copyfile(reference,W/'results/golden_reference_hashes.json')
metadata={}
for p in paths:
 if not p.is_file(): continue
 dest=W/('inputs' if p.name=='beam1m.json' else 'ro_dbs')/p.name
 temporary=dest.with_name(dest.name+'.copying')
 shutil.copyfile(p,temporary)
 assert temporary.stat().st_size==p.stat().st_size
 os.replace(temporary,dest)
 metadata[str(p)]={'bytes':p.stat().st_size,'copy':str(dest)}
 print('copied',p.name,flush=True)
for name in ('numeric.so','bootstrap.so'):
 if not (W/'lib'/name).exists():shutil.copyfile(Path('/home/vm/starling/diag_zero_api_20261115/lib')/name,W/'lib'/name)
shutil.copyfile('/home/vm/starling/diag_zero_api_20261115/out/d9_sample_60.jsonl',W/'inputs/d9_sample_60.jsonl')
(W/'results/copy_complete.json').write_text(json.dumps({'databases':35,'files':metadata,
 'method':'shutil.copyfile to temporary file, size check, atomic rename; no SQLite open',
 'hash_reference_origin':str(reference)},indent=2))
print('COPY_COMPLETE databases=35; SQLite opens on golden=0',flush=True)
