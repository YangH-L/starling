"""Result types. Plain dataclasses; no dependency on the Starling core."""
from __future__ import annotations

from dataclasses import dataclass, field, fields


@dataclass
class RememberResult:
    engram_ref: str
    statement_ids: list = field(default_factory=list)
    outcome: str = ""
    extraction_failed: bool = False
    failure_category: str = ""
    failure_detail: str = ""
    catalog_version: str = ""
    source_preserved: bool = False
    structured_claims_persisted: bool = False
    accepted_by_predicate: dict = field(default_factory=dict)
    rejected_by_predicate: dict = field(default_factory=dict)
    # Per-call diagnostics include opaque run IDs; keep legacy equality.
    channel_outcomes: dict = field(default_factory=dict, compare=False)


@dataclass(frozen=True)
class PendingEvent:
    key: str
    text: str
    interlocutor: str
    seq: int
    failure_category: str
    holder: str = ""


@dataclass
class EmbedStats:
    embedded: int = 0
    failed: int = 0
    source_embedded: int = 0
    source_failed: int = 0
    exhausted: int = 0
    source_exhausted: int = 0


@dataclass(frozen=True)
class StatementRow:
    id: str
    tenant_id: str
    holder_id: str
    holder_perspective: str
    subject_kind: str
    subject_id: str
    predicate: str
    object_kind: str
    object_value: str
    canonical_object_hash: str
    modality: str
    polarity: str
    confidence: float
    observed_at: str
    valid_from: str
    valid_to: str
    consolidation_state: str
    review_status: str
    evidence_json: str
    # The service serializes the whole row (spec §13.3); these three arrived after 4.4.
    affect_json: str = ""
    semantic_claim_json: str = ""
    source_spans_json: str = ""


@dataclass(frozen=True)
class SharedSourceResult:
    outcome: str
    engram_refs: tuple[str, ...] = ()
    unit_content_ids: tuple[str, ...] = ()
    documents: int = 0
    turns: int = 0
    audience_rows: int = 0
    seq: int = 0
    created_at: str = ""
    resolved_audience: tuple[str, ...] = ()


@dataclass(frozen=True)
class SourceUnit:
    content_id: str
    engram_ref: str
    clause_id: str
    speaker: str
    text: str
    observed_at: str = ""
    provenance: str = ""


@dataclass(frozen=True)
class SourceRecallHit:
    content_id: str
    engram_ref: str
    clause_id: str
    speaker: str
    text: str
    score: float
    session_id: str = ""
    observed_at: str = ""
    provenance: str = ""
    rrf_score: float = 0.0
    rrf_rank: int = 0
    kind: str = "source"


@dataclass(frozen=True)
class PlannerRecallResult:
    results: tuple[dict, ...] = ()
    source_results: tuple[SourceRecallHit, ...] = ()
    context_pack: str = ""
    abstained: bool = False
    abstention_reason: str = ""
    receipt: dict = field(default_factory=dict)
    plan_steps: tuple[dict, ...] = ()
    scopes_searched: tuple[str, ...] = ()


@dataclass(frozen=True)
class WorkingSetBlock:
    label: str
    title: str = ""
    content: str = ""
    tokens: int = 0


@dataclass(frozen=True)
class WorkingSetResult:
    render: str = ""
    blocks: tuple[WorkingSetBlock, ...] = ()
    truncated: tuple[str, ...] = ()


@dataclass(frozen=True)
class NestedBeliefChainLevel:
    level: int
    holder_id: str
    subject_id: str
    predicate: str
    object_kind: str
    object_value: str
    id: str = ""


@dataclass(frozen=True)
class NestedBeliefResult:
    content_id: str
    outer: StatementRow
    inner: StatementRow
    chain: tuple[NestedBeliefChainLevel, ...] = ()


@dataclass(frozen=True)
class CommitmentResult:
    content_id: str
    stmt: StatementRow
    state: str = ""
    deadline: str = ""


def from_fields(cls, data: dict):
    """Build dataclass `cls` from a service dict. Keys the class does not know are
    dropped, so a newer service that adds a field does not break an older client."""
    known = {item.name for item in fields(cls)}
    return cls(**{key: value for key, value in data.items() if key in known})
