-- 0041_shared_source_events.sql: M5 shared-perception left-brain idempotent receipts,
-- deterministic source_unit_meta.content_id lookup index, and events.audience_json.

CREATE TABLE IF NOT EXISTS shared_source_events (
    tenant_id              TEXT NOT NULL,
    event_key              TEXT NOT NULL,
    payload_sha256         TEXT NOT NULL,
    seq                    INTEGER NOT NULL,
    engram_refs_json       TEXT NOT NULL,
    unit_content_ids_json  TEXT NOT NULL,
    documents              INTEGER NOT NULL,
    turns                  INTEGER NOT NULL,
    audience_rows          INTEGER NOT NULL,
    created_at             TEXT NOT NULL,
    PRIMARY KEY (tenant_id, event_key)
);

ALTER TABLE source_unit_meta ADD COLUMN content_id TEXT NOT NULL DEFAULT '';
CREATE INDEX IF NOT EXISTS idx_source_unit_meta_content_id
    ON source_unit_meta(tenant_id, content_id);

ALTER TABLE events ADD COLUMN audience_json TEXT NOT NULL DEFAULT '';
