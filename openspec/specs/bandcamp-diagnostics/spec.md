# bandcamp-diagnostics Specification

## Purpose

Defines how Bandcamp diagnostics support investigation: tiered verbosity that reconstructs outcomes and metadata decisions per entity, without leaking sensitive stream locators or producing noisy logs.

## Requirements

### Requirement: Logs reconstruct outcomes and metadata decisions
Logs SHALL let an operator reconstruct, for each individual album or track, why an operation reached its outcome and why admitted metadata has its values, including source conflicts and every effective mutation.

#### Scenario: Tracing one entity's metadata path
- **WHEN** an operator investigates an admitted album or track
- **THEN** the records SHALL allow reconstructing its source facts, each effective mutation, and the resulting admitted values

#### Scenario: Metadata conflict affects admission
- **WHEN** source facts conflict and the system chooses an authoritative value
- **THEN** the diagnostic record SHALL explain the conflict and the effective value

### Requirement: Verbosity tiers serve investigation depth
Bandcamp diagnostics SHALL be tiered so a default-verbosity run gives a quick-glance picture of normal operation — coarse lifecycle milestones, batch summaries, degraded execution, and terminal failures — enough to narrow the scope of an issue, while deeper tiers progressively reveal per-entity detail such as metadata mutations, raw source snapshots, and wire-level fetch metrics on demand. Tiers SHALL be separately enable-able so operators can trade noise against detail.

#### Scenario: Normal-operation glance
- **WHEN** an import or playback routine runs at default verbosity
- **THEN** info- and warning-level records SHALL convey milestones, batch summaries, and failures without per-field noise

#### Scenario: Deeper investigation on demand
- **WHEN** an operator enables a deeper verbosity tier
- **THEN** per-entity detail such as metadata deltas, raw source snapshots, or fetch metrics SHALL become available

#### Scenario: Degraded execution is visible by default
- **WHEN** an operation degrades or fails terminally during a default-verbosity run
- **THEN** a warning-level record SHALL be emitted without enabling deeper tiers

### Requirement: In-flight operations expose lifecycle and duration
Network-facing and batch operations SHALL make their lifecycle observable: started events paired with completed events carrying elapsed time, and scope or batch aggregations reporting total elapsed duration, so operators can distinguish slow work from stalled work.

#### Scenario: Network request completes
- **WHEN** a network-facing operation completes
- **THEN** the system SHALL emit both a started and a completed record with elapsed time

#### Scenario: Stalled operation is detectable
- **WHEN** a started operation never reports completion
- **THEN** the open started record SHALL reveal the in-flight or stalled work

#### Scenario: Batch phase completes
- **WHEN** a scope or batch phase completes
- **THEN** the system SHALL emit a milestone with total elapsed duration

### Requirement: Records correlate by stable entity identity
Diagnostic records SHALL correlate by stable album or track identity, falling back to the full canonical URL only before an entity ID is established. Synthetic job or request counters SHALL NOT replace entity identity.

#### Scenario: Entity ID is known
- **WHEN** a diagnostic concerns an identified album or track
- **THEN** the record SHALL use that stable ID and SHALL NOT repeat the URL

#### Scenario: Entity ID is not yet known
- **WHEN** a diagnostic occurs before an entity ID is established
- **THEN** the record SHALL use the full canonical URL as its correlation key

### Requirement: Failure logging is singular and noise-free
Each retry and terminal failure SHALL be logged once, at warning level, by the boundary that decides it; upstream propagation and user cancellation SHALL be silent, as SHALL routine direct mappings and unchanged values.

#### Scenario: Retry or terminal failure
- **WHEN** a request is retried or finally fails
- **THEN** exactly one warning-level record SHALL be emitted at its deciding boundary

#### Scenario: Failure propagates upward
- **WHEN** an upstream layer handles a retry or terminal failure
- **THEN** the system SHALL not emit a duplicate record

#### Scenario: User cancellation
- **WHEN** an operation is cancelled by the user
- **THEN** the system SHALL not emit a failure record

#### Scenario: Routine event
- **WHEN** a value is directly mapped, implicitly inherited, or unchanged
- **THEN** the system SHALL remain silent for that event

### Requirement: Sensitive stream locators are contained
Logs SHALL NOT leak signed stream credentials: stream locators carrying query tokens SHALL appear only inside verbatim raw source snapshots, and logged canonical URLs SHALL identify the resource (scheme, host, path, including custom domains) without query, fragment, or userinfo components.

#### Scenario: Canonical URL contains credential-bearing components
- **WHEN** a canonical URL contains query, fragment, or userinfo
- **THEN** the logged URL SHALL strip those components while preserving the resource identity

#### Scenario: Signed locator outside a raw snapshot
- **WHEN** a signed stream locator would appear outside a verbatim raw source snapshot
- **THEN** the system SHALL not include the signed locator
