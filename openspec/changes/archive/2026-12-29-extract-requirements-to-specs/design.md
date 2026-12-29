# Design

## Context

See proposal.md - Why. Approach-shaping constraints:

- The plugin is already built and tested, and this change produces documentation only, so verification is CLI validation and coverage audit rather than the code test gate.
- `AGENTS.md` is the sole requirements authority today, and its domain sections overlap heavily with intended spec content: behavior moves to the specs, engineering guidance stays, and neither restates the other.

## Decisions

1. **Capability split follows observable pipeline concerns, not code layers.** `bandcamp-resolution` (URL input → release results), `bandcamp-track-lifecycle` (identity, persistence, refresh), `bandcamp-host-integration` (Fooyin import and playback), `bandcamp-diagnostics` (observability). The split mirrors the `AGENTS.md` layer table but expresses each concern as user/operator-observable behavior. *Alternative:* one monolithic `bandcamp` capability — rejected: a single large spec makes deltas and review harder; per-layer specs would leak internals.

2. **Distillation lens: specs own durable promises; mechanism and enumeration belong to code and `AGENTS.md`.** Requirement text states behavior only; concrete field lists, processor inventories, severity/category mappings, and bound inventories stay in code. Rationale: a spec should change only when a promise changes — an enumeration pins implementation, so every implementation change would demand a matching spec edit. *Alternative:* lossless extraction — rejected: it recreates the rigid-law maintenance churn the change exists to prevent.

3. **Audit-surfaced baseline additions are included, not deferred.** Validated URL input, discography ordering, and playlist destination were not extracted from `AGENTS.md`; they surfaced during the coverage audit, were verified against code, and were added as baseline requirements because specs should capture existing user-facing behavior. *Alternative:* defer to a future change — rejected: known behavior would remain unspecced with no trigger to spec it later.

4. **The `AGENTS.md` rewrite delegates behavior without becoming an index.** The domain-invariant sections are removed from `AGENTS.md` — behavior requirements live only in the specs. The proposal's brief spec-first development note (custom preset; behavior changes go through an OpenSpec change before code) is the only trace `AGENTS.md` keeps of the specs; where specs live is a framework contract, not restated. `AGENTS.md` keeps what specs do not own: engineering principles, the layer/ownership table, boundary-validation and host-seam trust rules, and the verification gate. Logging content does not survive as a mechanics class: `bandcamp-diagnostics` carries every behavioral promise, and the residue (category and event naming, level-filtering technique, call-site directives) is code-inferable under the split rule. Split rule: specs own the behavioral *what*; `AGENTS.md` and code own the mechanics *how*. *Alternatives:* keep the domain invariants restated in `AGENTS.md` alongside the specs (status quo) — rejected: dual authority invites drift; replace the removed sections with per-section spec pointers — rejected: turns `AGENTS.md` into a compilation of specs instead of engineering guidance; have the note explicitly point at the specs directory — rejected: "OpenSpec-first" already conveys where artifacts live.

## Risks / Trade-offs

- [`AGENTS.md` slimming loses durable guidance] → section-by-section audit against the deltas; anything not specced stays in `AGENTS.md`.
- Trade-off: specs are less exhaustive than `AGENTS.md` was — accepted per the distillation lens (decision 2).
