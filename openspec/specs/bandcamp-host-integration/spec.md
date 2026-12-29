# bandcamp-host-integration Specification

## Purpose

Defines how resolved Bandcamp releases are imported and played through Fooyin without blocking the host, losing playlist order, or leaving asynchronous work in an indeterminate state.

## Requirements

### Requirement: Imported tracks appear in playlist order
Tracks SHALL be published to the playlist in the order the user submitted them, regardless of the internal completion order of stream probing and commits.

#### Scenario: Probes finish out of order
- **WHEN** multiple import jobs probe concurrently but finish in a different order
- **THEN** the system SHALL insert their tracks in the original playlist order

#### Scenario: Probing is disabled
- **WHEN** stream probing is disabled for an import
- **THEN** the system SHALL still insert tracks in playlist order

### Requirement: Cancellation withdraws uncommitted import work
Cancellation SHALL immediately discard uncommitted work and abort in-flight probing and persistence operations.

#### Scenario: Cancellation during probing
- **WHEN** an import is cancelled while stream probes are active
- **THEN** the system SHALL abort the probes and discard tracks that have not been committed

#### Scenario: Cancellation after a committed scope
- **WHEN** some scopes were already committed before cancellation
- **THEN** those committed scopes SHALL remain while all uncommitted work is withdrawn

### Requirement: Fooyin UI remains responsive
The system SHALL NOT perform blocking network waits on Fooyin's UI thread.

#### Scenario: Slow network response
- **WHEN** a Bandcamp request is slow
- **THEN** the system SHALL continue asynchronous work without blocking Fooyin's UI thread

### Requirement: External work is bounded and fails explicitly
The system SHALL enforce explicit bounds on Bandcamp external work so that no operation can exhaust host resources; violating a bound SHALL produce a structured failure rather than silent truncation.

#### Scenario: Oversized response
- **WHEN** a response exceeds the configured limit
- **THEN** the system SHALL fail explicitly instead of returning a truncated source document

#### Scenario: Retry budget exhausted
- **WHEN** attempts exceed the configured retry budget
- **THEN** the system SHALL return a failure outcome

#### Scenario: Redirect loop
- **WHEN** redirects exceed the configured limit
- **THEN** the system SHALL fail explicitly

### Requirement: Async lifecycle stays deterministic across teardown
Every asynchronous operation SHALL reach exactly one of Success, Failure, or Cancelled and deliver it exactly once while its receiver is alive. Shutdown or destruction SHALL cancel and clean up child operations and dialogs deterministically, suppress callbacks whose receiver no longer exists, and let surviving background work complete safely without blocking Fooyin's UI thread or crashing the host.

#### Scenario: Operation completes
- **WHEN** an asynchronous operation finishes normally
- **THEN** the system SHALL deliver exactly one terminal outcome

#### Scenario: Operation is cancelled
- **WHEN** an asynchronous operation is cancelled
- **THEN** the system SHALL deliver Cancelled and no later Success or Failure

#### Scenario: Shutdown with pending work
- **WHEN** the plugin shuts down with child operations or dialogs active
- **THEN** the system SHALL cancel and clean them up deterministically and SHALL suppress callbacks whose receiver no longer exists

#### Scenario: Worker outlives the plugin object
- **WHEN** a background worker finishes after its owning plugin object has been torn down
- **THEN** the system SHALL complete safely without blocking the UI thread or crashing Fooyin

### Requirement: Imports honor the user's playlist destination
Imported tracks SHALL be placed in the playlist destination the user chooses: a new playlist when the user opts for one, otherwise the existing destination playlist.

#### Scenario: New playlist chosen
- **WHEN** the user opts to create a new playlist for an import
- **THEN** the imported tracks SHALL be placed in a new playlist

#### Scenario: Existing destination
- **WHEN** the user does not opt for a new playlist and a valid destination exists
- **THEN** the imported tracks SHALL be placed in the destination playlist

### Requirement: Pending imports respect playlist availability
Before playlist insertion, the system SHALL check whether the target playlist still exists and is writable and SHALL NOT insert into a missing or read-only playlist.

#### Scenario: Playlist is deleted before insertion
- **WHEN** the target playlist no longer exists when an import reaches insertion
- **THEN** the system SHALL not insert into a different or missing playlist

#### Scenario: Playlist becomes read-only
- **WHEN** the target playlist is no longer writable
- **THEN** the system SHALL not mutate it

### Requirement: Expected failures produce explicit outcomes
Expected Bandcamp failures SHALL be reported as explicit failure outcomes rather than exceptions or fabricated successful results.

#### Scenario: Decoder cannot open a stream
- **WHEN** the decoder fails to open or read a Bandcamp stream
- **THEN** the system SHALL report a failure outcome and keep Fooyin running

### Requirement: Playback proceeds only with a prepared stream
Playback of a Bandcamp track SHALL start only with a stream prepared through asynchronous playback preparation, which SHALL NOT block Fooyin's UI thread.

#### Scenario: Playback preparation succeeds
- **WHEN** a Bandcamp track is played and preparation delivers a playable stream
- **THEN** playback SHALL proceed with that prepared stream

#### Scenario: Preparation cannot produce a playable stream
- **WHEN** playback preparation cannot produce a playable stream
- **THEN** the system SHALL NOT start playback of that track

### Requirement: Background read-ahead reacts to the host's playback context
When the host announces an upcoming Bandcamp track, the system SHALL prepare its stream ahead of playback as best-effort background work that never blocks or delays playback. At playback time, whether the prepared stream is reused or re-resolved follows the freshness criteria of `bandcamp-track-lifecycle#stream-refresh-uses-release-identity-and-freshness`.

#### Scenario: Read-ahead never delays playback
- **WHEN** read-ahead runs for an announced upcoming track
- **THEN** it SHALL remain background, best-effort work that never blocks or delays playback

#### Scenario: Fresh read-ahead stream is reused
- **WHEN** playback preparation finds a read-ahead stream still within the freshness window
- **THEN** the system SHALL reuse it instead of resolving the release again
