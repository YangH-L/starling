-- 0042: M5 atomic holder read cutoffs, receipt v2, authoritative audience,
-- witness provenance, historical commitment transitions, trigger fired_at,
-- unresolved content-ID backfill ledger, and zvec fallback membership.

ALTER TABLE shared_source_events
    ADD COLUMN resolved_audience_json TEXT NOT NULL DEFAULT '[]';

ALTER TABLE shared_source_events
    ADD COLUMN receipt_version INTEGER NOT NULL DEFAULT 1;

ALTER TABLE shared_source_events
    ADD COLUMN request_sha256 TEXT NOT NULL DEFAULT '';

CREATE TABLE IF NOT EXISTS holder_read_cutoffs (
    tenant_id TEXT NOT NULL,
    holder_id TEXT NOT NULL,
    cutoff_ts TEXT NOT NULL,
    PRIMARY KEY (tenant_id, holder_id)
);

ALTER TABLE statements
    ADD COLUMN audience_authoritative INTEGER NOT NULL DEFAULT 0;

ALTER TABLE cognizer_presence_log
    ADD COLUMN witness_provenance TEXT NOT NULL DEFAULT 'authoritative';

UPDATE cognizer_presence_log
    SET witness_provenance = 'legacy';

ALTER TABLE commitment_triggers
    ADD COLUMN fired_at TEXT;

CREATE TABLE IF NOT EXISTS commitment_transitions (
    id TEXT PRIMARY KEY,
    tenant_id TEXT NOT NULL,
    stmt_id TEXT NOT NULL,
    from_state TEXT NOT NULL DEFAULT '',
    state TEXT NOT NULL,
    broken_count INTEGER NOT NULL DEFAULT 0,
    deadline TEXT,
    transitioned_at TEXT NOT NULL
);

CREATE INDEX IF NOT EXISTS idx_commitment_transitions_lookup
    ON commitment_transitions(tenant_id, stmt_id, transitioned_at);

CREATE TABLE IF NOT EXISTS source_unit_backfill_unresolved (
    tenant_id TEXT NOT NULL,
    engram_ref TEXT NOT NULL,
    clause_id TEXT NOT NULL,
    reason TEXT NOT NULL,
    recorded_at TEXT NOT NULL,
    PRIMARY KEY (tenant_id, engram_ref, clause_id)
);

CREATE TABLE IF NOT EXISTS zvec_vectors (
    tenant_id TEXT NOT NULL,
    stmt_id TEXT NOT NULL,
    vector_blob BLOB NOT NULL,
    deleted INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (tenant_id, stmt_id)
);
