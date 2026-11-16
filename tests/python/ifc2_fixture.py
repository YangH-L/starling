import json,sqlite3

def authorize(conn,sid,tenant,readers,at="2020-01-01T00:00:00Z"):
    row=conn.execute("SELECT evidence_json FROM statements WHERE id=? AND tenant_id=?",(sid,tenant)).fetchone()
    if row is None:return
    refs=json.loads(row[0])
    if not refs:
        refs=[{"engram_ref":"ifc2-fixture:"+sid}]
        conn.execute("UPDATE statements SET evidence_json=? WHERE id=? AND tenant_id=?",(json.dumps(refs),sid,tenant))
    for ref in refs:
        source=ref.get("engram_ref",ref.get("engram_id",""))
        if not source:continue
        conn.execute("INSERT OR IGNORE INTO engrams(id,tenant_id,source_kind,ingest_policy,ingest_mode,privacy_class,source_item_id,content_hash,payload_inline,retention_mode,created_at) VALUES(?,?,'test','test','test','test',?,?,'explicit shared fixture evidence','audit_retain',?)",(source,tenant,source,source,at))
        for party in readers:
            conn.execute("INSERT OR IGNORE INTO cognizer_presence_log(id,tenant_id,cognizer_id,engram_id,observed_at,channel) VALUES(?,?,?,?,?,'direct')",(tenant+":"+party+":"+source,tenant,party,source,at))

def own_sources(path,readers=None):
    with sqlite3.connect(str(path)) as conn:
        for sid,tenant,holder in conn.execute("SELECT id,tenant_id,holder_id FROM statements").fetchall():
            authorize(conn,sid,tenant,readers or [holder])

def wrap_seeds(monkeypatch,module):
    for name in ("seed_history_statements","seed_gold_statements"):
        original=getattr(module,name)
        def wrapped(path,*args,_original=original,**kwargs):
            out=_original(path,*args,**kwargs);own_sources(path);return out
        monkeypatch.setattr(module,name,wrapped)
