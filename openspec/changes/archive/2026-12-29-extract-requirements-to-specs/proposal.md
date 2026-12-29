# Proposal

## Why

[AGENTS.md](../../../AGENTS.md) combines durable Bandcamp behavior with engineering conventions and contributor workflows, and the project has no OpenSpec baseline. Separating testable domain and runtime requirements into stable specs will make future behavior changes explicit and reviewable without turning implementation preferences into product requirements.

## What Changes

- Add specs for the plugin's durable resolution, track lifecycle, Fooyin host integration, and diagnostics behavior; no runtime behavior change is intended.
- Reduce `AGENTS.md` to engineering principles, architectural boundaries, internal trust rules, and contributor guidance, including a brief spec-first development note that mentions the custom preset and prefers that workflow.
- Keep KISS/YAGNI, layer and file ownership, Fooyin test-seam guidance, documentation boundaries, and build/format/test commands in project guidance rather than product specs.

## Capabilities

### New Capabilities

- `bandcamp-resolution`: Resolve Bandcamp albums, tracks, and discographies with validated URL input, source/domain separation, upward-only fetching, configured discography ordering, authority and reconciliation, normalization, and scope atomicity.
- `bandcamp-track-lifecycle`: Maintain canonical track identity, persisted transport state, observed stream properties, snapshot merging, and refresh behavior.
- `bandcamp-host-integration`: Import and play resolved tracks through Fooyin with playlist destinations, ordered commits, cancellation, resource bounds, prepared playback, and deterministic async completion.
- `bandcamp-diagnostics`: Emit tiered, entity-correlated Bandcamp diagnostics that reconstruct outcomes and metadata decisions without leaking sensitive stream locators or adding noise.

### Modified Capabilities

None.
