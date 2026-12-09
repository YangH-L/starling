-- 0044: Allow 'timeout' grounding act for timeout downgrade audit and historical replay.

CREATE TABLE grounding_acts_new (
    id TEXT PRIMARY KEY,
    tenant_id TEXT NOT NULL,
    common_ground_id TEXT NOT NULL,
    act TEXT NOT NULL CHECK (act IN
        ('assert','acknowledge','repair','withdraw','supersede',
         'expire','unground','timeout')),
    actor_cognizer_id TEXT,
    statement_id TEXT,
    occurred_at TEXT NOT NULL,
    metadata_json TEXT NOT NULL DEFAULT '{}'
);

INSERT INTO grounding_acts_new
    SELECT id, tenant_id, common_ground_id, act, actor_cognizer_id,
           statement_id, occurred_at, metadata_json
    FROM grounding_acts;

DROP TABLE grounding_acts;
ALTER TABLE grounding_acts_new RENAME TO grounding_acts;

CREATE INDEX idx_grounding_acts_cg
    ON grounding_acts(tenant_id, common_ground_id, occurred_at);
