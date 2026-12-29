# bandcamp-track-lifecycle Specification

## Purpose

Defines the durable identity and persistence contract for Bandcamp tracks imported into Fooyin, including mutable stream state, user metadata preservation, and stream refresh behavior.

## Requirements

### Requirement: Bandcamp track identity is canonical and immutable
Every Fooyin Bandcamp track SHALL use `bandcamp://track/<trackId>` as its immutable filepath regardless of whether it was imported from an album, track page, or discography.

#### Scenario: Same track enters through different scopes
- **WHEN** the same Bandcamp track ID is imported from an album and from its track page
- **THEN** both imports SHALL produce the same `bandcamp://track/<trackId>` filepath

#### Scenario: Track is re-imported
- **WHEN** an existing Bandcamp track is re-imported
- **THEN** its filepath SHALL remain unchanged

### Requirement: Transport state is separate from user metadata
Mutable playback locators SHALL be persisted as Fooyin extra properties separately from user-edited metadata, and the release source URL SHALL identify the highest containing release.

#### Scenario: Album member transport state
- **WHEN** an album member track is imported
- **THEN** its persisted source URL SHALL be the containing album URL while its stream locators remain in extra properties

#### Scenario: Standalone track transport state
- **WHEN** a standalone track is imported
- **THEN** its persisted source URL SHALL be its own track URL

### Requirement: Stream properties come only from observations
Stream properties SHALL be discovered from actual decoder or read results, and only observed values SHALL be merged; Bandcamp source fields SHALL NOT be used to infer them.

#### Scenario: Source metadata contains a stream value
- **WHEN** Bandcamp source metadata includes a stream property such as codec or bitrate but no decoder observation is available
- **THEN** the system SHALL NOT populate that property from the source field

#### Scenario: Partial observation is merged
- **WHEN** only some stream properties are observed
- **THEN** the system SHALL merge only those observed properties and leave unrelated properties unchanged

### Requirement: Re-import and refresh preserve resident user data
At commit start, re-importing or refreshing an existing track SHALL snapshot resident records and merge only the submitted stream or transport properties, preserving user-edited metadata and extra tags.

#### Scenario: User edited metadata and extra tags
- **WHEN** a resident track has user-edited metadata or extra tags and is re-imported
- **THEN** those user values SHALL be preserved

#### Scenario: Library and playlist residents differ
- **WHEN** both a library resident and a playlist occurrence exist
- **THEN** the snapshot SHALL prefer the library resident over the playlist occurrence

#### Scenario: Only transport properties are submitted
- **WHEN** a refresh submits only new stream or transport properties
- **THEN** unrelated resident metadata and extra tags SHALL remain unchanged

### Requirement: Stream refresh uses release identity and freshness
Manual refresh and playback preparation SHALL refresh streams that are expired, whose remaining lifetime cannot be verified, or that lie within the configured refresh window, by resolving the track's canonical release source URL and matching tracks by stable ID.

#### Scenario: Expired or unverifiable stream
- **WHEN** a persisted stream is expired or its remaining lifetime cannot be verified
- **THEN** the system SHALL resolve its release source URL and refresh the matching track

#### Scenario: Stream beyond refresh window
- **WHEN** a stream's remaining lifetime is verified and beyond the configured refresh window
- **THEN** the system SHALL NOT refresh it

#### Scenario: Multiple tracks share a release
- **WHEN** several tracks from one release need refresh
- **THEN** the system SHALL deduplicate release resolution and match each refreshed track by stable ID
