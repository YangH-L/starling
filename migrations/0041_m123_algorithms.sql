-- Left P3 is physically separate from right-brain statements.
CREATE TABLE left_episode_gists (
    tenant_id TEXT NOT NULL,
    id TEXT NOT NULL,
    episode_id TEXT NOT NULL,
    text TEXT NOT NULL CHECK(length(text)>0),
    source_engrams TEXT NOT NULL CHECK(json_valid(source_engrams) AND json_array_length(source_engrams)>0),
    visible_to TEXT NOT NULL CHECK(json_valid(visible_to) AND json_array_length(visible_to)>0),
    created_at TEXT NOT NULL,
    PRIMARY KEY(tenant_id,id)
);
CREATE INDEX idx_left_gist_episode ON left_episode_gists(tenant_id,episode_id,created_at);
-- Cursor survives scheduler recreation; bucket identities include consolidated
-- rows so op_compress cannot shift the remaining candidates toward old rows.
ALTER TABLE replay_scheduler_state ADD COLUMN sample_cursor INTEGER NOT NULL DEFAULT 0;
-- Non-destructive general-fact edges. Legacy right-brain conflict machinery
-- remains separate; neither statement state nor historical evidence is erased.
CREATE TABLE left_state_supersedes (
    tenant_id TEXT NOT NULL,
    newer_id TEXT NOT NULL,
    older_id TEXT NOT NULL,
    effective_at TEXT NOT NULL,
    slot_dimension TEXT NOT NULL,
    PRIMARY KEY(tenant_id,newer_id,older_id),
    CHECK(newer_id<>older_id),
    FOREIGN KEY(newer_id,tenant_id) REFERENCES statements(id,tenant_id),
    FOREIGN KEY(older_id,tenant_id) REFERENCES statements(id,tenant_id)
);
CREATE INDEX idx_left_state_old ON left_state_supersedes(tenant_id,older_id,effective_at);
