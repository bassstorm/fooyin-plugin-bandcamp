# bandcamp-resolution Specification

## Purpose

Defines how Bandcamp album, track, and discography URLs are resolved into reliable release results while preserving source authority, metadata provenance, and scope-specific failure behavior.

## Requirements

### Requirement: Submitted URLs are validated at the input boundary
The system SHALL validate user-submitted URLs at the input boundary before any network activity: album, track, and discography pages are accepted on any domain, and rejected input SHALL be reported explicitly per item.

#### Scenario: Mixed valid and invalid submissions
- **WHEN** a multi-line submission contains valid Bandcamp URLs and invalid lines
- **THEN** the system SHALL reject the invalid lines with explicit per-item feedback and SHALL proceed with the valid ones

#### Scenario: Custom domain acceptance
- **WHEN** a submitted album, track, or discography URL uses a custom domain
- **THEN** the system SHALL accept it as a valid Bandcamp page URL

### Requirement: Domain admission requires complete source facts
The system SHALL validate Bandcamp source data at the resolution boundary and SHALL admit only entities with a positive stable ID, canonical release source URL, nonblank title, and valid HTTPS stream URL for tracks.

#### Scenario: Required source fields are missing
- **WHEN** a Bandcamp page omits a required identity, title, or track stream field
- **THEN** the affected resolution SHALL fail explicitly instead of producing an incomplete domain result

#### Scenario: Valid source data is admitted
- **WHEN** a page provides all required fields and a valid HTTPS track stream
- **THEN** the system SHALL produce the corresponding album or track result

### Requirement: Resolution fetches only upward
The system SHALL fetch authority and context only from containing releases and SHALL NOT fetch pages for individual album-member tracks.

#### Scenario: Album input
- **WHEN** an album URL is requested
- **THEN** the system SHALL fetch the album page and resolve its listed children without fetching member track pages

#### Scenario: Track input with a parent
- **WHEN** a track page declares a parent album
- **THEN** the system SHALL fetch the track page and its parent album page and reconcile the selected track by stable ID

#### Scenario: Discography input
- **WHEN** a discography listing has continuation pages
- **THEN** the system SHALL unfold the continuation pages and resolve referenced releases without fetching album-member track pages

### Requirement: Discography releases follow the configured order
Discography releases SHALL be emitted in the page listing order by default, or sorted by release date ascending or descending when the user selects that order.

#### Scenario: Default listing order
- **WHEN** a discography is resolved without a chosen sort order
- **THEN** releases SHALL be emitted in the page listing order

#### Scenario: Chronological order
- **WHEN** the user selects ascending or descending discography order
- **THEN** releases SHALL be ordered by release date in that direction

### Requirement: Standalone tracks require explicit no-parent evidence
The system SHALL treat a track as standalone only when its page provides explicit no-parent evidence; a declared parent that cannot be validated SHALL fail rather than silently becoming standalone.

#### Scenario: Explicit no-parent evidence
- **WHEN** a track page explicitly states that it has no parent and provides a usable stream
- **THEN** the system SHALL resolve it as a standalone track

#### Scenario: Invalid declared parent
- **WHEN** a track declares an album ID but its parent link is invalid
- **THEN** the system SHALL fail the track resolution instead of treating it as standalone

### Requirement: Parent album is authoritative
The resolved parent album SHALL be authoritative for album metadata, declared membership, track count, and album-backed track streams; an unavailable album child stream SHALL NOT be replaced with an older track-page stream.

#### Scenario: Album child stream is unavailable
- **WHEN** the parent album lists a child whose stream is unavailable
- **THEN** the system SHALL fail the affected album resolution rather than using an older track-page stream

#### Scenario: Album metadata conflicts with track page
- **WHEN** the parent album and track page disagree about album metadata
- **THEN** the system SHALL use the parent album values

### Requirement: Album-child facts take precedence
Explicit album-child values SHALL precede conflicting track-page equivalents for the same field, and a missing child field SHALL fall back to the explicit track-page value.

#### Scenario: Conflicting child and track values
- **WHEN** an album child explicitly provides a title or track number that conflicts with the track page
- **THEN** the system SHALL retain the explicit album-child value

#### Scenario: Missing child field
- **WHEN** an album child omits an optional field that the track page explicitly provides
- **THEN** the system SHALL use the explicit track-page value for that field

### Requirement: Gap-filling values never overwrite explicit facts
Fallback, inherited, or inferred values SHALL apply only to fields that are otherwise missing and SHALL NOT overwrite explicit source values.

#### Scenario: Track and album dates differ
- **WHEN** a track has an explicit release date different from its parent album
- **THEN** the system SHALL preserve the track's explicit date

#### Scenario: Track date is missing
- **WHEN** a track has no explicit release date and its parent album does
- **THEN** the system SHALL inherit the album date

### Requirement: Metadata refinement is narrow and preserves identity
The system SHALL limit metadata refinement to narrow, supported normalizations, each applied only when its safety preconditions hold. Refinement SHALL preserve required fields and legitimate metadata differences, and SHALL NOT change track identity, canonical source URL, or stream URL.

#### Scenario: Unsafe artist inference
- **WHEN** sibling tracks have explicit but different artists
- **THEN** the system SHALL NOT infer or overwrite those artists

#### Scenario: Valid title cleanup
- **WHEN** a dirty title matches the supported cleanup rule
- **THEN** the system SHALL remove only the redundant prefix and preserve a nonblank title

### Requirement: Whole album resolution is atomic by default
The album scope SHALL be all-or-nothing by default: one unresolved declared child fails the whole album. The user MAY explicitly opt into incomplete album import for a submission; opting in SHALL permit admitting the album without every declared child, but SHALL NOT weaken album metadata validation or the validity requirements applied to each admitted child.

#### Scenario: One broken child
- **WHEN** any declared album child cannot be admitted with a valid stream
- **THEN** the system SHALL fail the whole album and publish no partial track subset

#### Scenario: Complete album
- **WHEN** all declared children and the album metadata are valid
- **THEN** the system SHALL resolve the complete album

#### Scenario: Opt-in with a broken child
- **WHEN** the user opts into incomplete album import and a declared child cannot be admitted with a valid stream
- **THEN** the system SHALL publish the album with only its valid children

#### Scenario: Declared total after incomplete admission
- **WHEN** children were discarded under incomplete album import
- **THEN** the album SHALL keep the declared member total

### Requirement: Selected-track resolution ignores unrelated sibling failures
The system SHALL resolve a selected album track when the parent metadata and selected child are valid even if unrelated siblings are broken, while retaining the full declared album track count.

#### Scenario: Unrelated sibling is broken
- **WHEN** an unrelated album child is invalid
- **THEN** the system SHALL still resolve the valid selected child and retain the full declared track count

#### Scenario: Selected child is broken
- **WHEN** the selected child cannot be matched or admitted
- **THEN** the system SHALL fail that track selection

### Requirement: Collection items resolve independently
For each valid submitted collection item, the system SHALL produce its own resolution outcome and SHALL NOT abort unrelated items when one item fails.

#### Scenario: One valid item fails during resolution
- **WHEN** a multi-URL submission contains one valid item that later fails resolution and one valid item that succeeds
- **THEN** the system SHALL return a failure for the failed item and a result for the successful item
