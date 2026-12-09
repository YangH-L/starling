-- 0043: M5 pre-expansion request fingerprint and zvec tombstone marker.

ALTER TABLE shared_source_events
    ADD COLUMN request_sha256 TEXT NOT NULL DEFAULT '';

ALTER TABLE zvec_vectors
    ADD COLUMN deleted INTEGER NOT NULL DEFAULT 0;
