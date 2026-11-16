-- IFC2 labels are explicit identity sets, immutable at ingest (no bit overflow).
CREATE TABLE engram_ifc_labels (
 tenant_id TEXT NOT NULL, engram_ref TEXT NOT NULL,
 readers_json TEXT NOT NULL CHECK(json_valid(readers_json) AND json_array_length(readers_json)>0),
 valid_time TEXT NOT NULL, channel_kind TEXT NOT NULL,
 session_id TEXT NOT NULL, turn_index INTEGER NOT NULL,
 PRIMARY KEY(tenant_id,engram_ref),
 FOREIGN KEY(engram_ref,tenant_id) REFERENCES engrams(id,tenant_id)
);
ALTER TABLE left_episode_gists ADD COLUMN scope_id TEXT NOT NULL DEFAULT '';
ALTER TABLE left_episode_gists ADD COLUMN status TEXT NOT NULL DEFAULT 'PLANNED/ATTEMPTED';
ALTER TABLE left_episode_gists ADD COLUMN anchor_turn_id TEXT NOT NULL DEFAULT '';
