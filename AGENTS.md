# Engineering Guidance

Durable engineering principles, architectural boundaries, and workflow rules governing this codebase. Concrete schemas, field mappings, and API signatures live in the code itself.

## 1. Core Engineering Principles

### Clean Architecture & Single Responsibility

Each stage of the pipeline has one clear owner and responsibility:

| Stage | Responsibility | Does Not Own |
| --- | --- | --- |
| **HTTP Client** (`bandcampclient.*`) | Bounded single-request HTTP fetch, redirect handling, effective URL, and reply lifetime. | Retries, HTML/JSON parsing, or caching. |
| **Parser** (`bandcampparser.*`, `bandcamphtmlreader.*`) | Extracting Bandcamp `data-tralbum` JSON and discography listing structure into typed candidates with provenance. | Network requests, cross-page reconciliation, or final scope validity. |
| **Assembly & Admission** (`bandcampassembly.*`) | Reconciling track and parent-album candidates, enforcing authority rules, and validating required fields for the requested scope. | Raw HTML/JSON access or heuristic title/number cleanup. |
| **Post-Processors** (`bandcamppostprocessor.*`) | Ordered semantic refinement of admitted album metadata (first) and track metadata (second). | Rejecting resources, removing tracks, changing identities/streams, or raw source access. |
| **Resolver & Orchestrator** (`bandcampattemptsupervisor.*`, `bandcamplistingresolver.*`, `bandcampreleaseresolver.*`, `bandcamporchestrator.*`, `bandcampresolutionservice.*`) | Discography discovery and unfolding, request deduplication, shared live page loads, parent acquisition, bounded parallelism, and canonical playlist ordering. | Source parsing, Fooyin database/playlist mutations, or stream-property probing. |
| **Host Import Pipeline** (`bandcampimportpipeline.*`, `bandcampimportcontroller.*`) | Reactive import lifecycle (`StreamProbing`, `LibraryCommit`, `PlaylistInsert`), preserving playlist order with decoupled probe concurrency. | Bandcamp source parsing, resolution, or metadata normalization. |
| **Fooyin Integration** (`bandcampfooyintrack.*`, `bandcamplibrarygateway.*`, `bandcampstreamprobe.*`, `bandcamprefreshcontroller.*`, `bandcampprefetchcontroller.*`, `bandcampplaybackpreparation.*`, `bandcampplayback.*`, `bandcampprogressdialog.*`, `bandcampplugin.*`) | Projecting domain tracks to Fooyin tracks, stream-property probing, one-way snapshot metadata/transport writes, stream refresh, background upcoming-release read-ahead through passive transport handoff, playback bridging, and UI integration. | Metadata normalization or Bandcamp source interpretation. |

Do not split a single state machine across layers or mix UI batch workflows with single-track audio-thread preparation. Each post-processor owns and mutates a single metadata field, so its name uniquely identifies the field it changes.

```mermaid
flowchart LR
    subgraph Tier1["Tier 1: Domain Resolution Engine"]
        DD["Stage 1: DiscographyDiscovery"] --> RR["Stage 2: ReleaseResolution"]
        RR --> RO["Stage 3: ReleaseOrdering"]
        RO --> SR["Output: BandcampScopeResult"]
    end
    subgraph Tier2["Tier 2: Host Import Pipeline"]
        SR --> Q["ImportJob: Queued"]
        Q --> SP["Stage 1: StreamProbing (concurrent)"]
        SP --> LC["Stage 2: LibraryCommit (strictly serial)"]
        LC --> PI["Stage 3: PlaylistInsert"]
        PI --> OUT["Outcome: BandcampImportSummary"]
        Q -. "probe disabled" .-> LC
    end
```

The host import pipeline decouples stream-probing concurrency from strictly ordered playlist commits.

### KISS & YAGNI

- Build only what production code uses today. Do not introduce speculative abstractions, unused scope/clock wrappers, or test-only hooks in production headers.
- Avoid redundant multi-pass work (such as building duplicate JSON DOM trees) when a single pass suffices.
- Share stateless helpers and compiled regular expressions rather than duplicating them across translation units.

### Boundary Validation & Internal Trust

- **Validate untrusted input once at the entry boundary** that interprets it:
  - User URL inputs at the URL parser/dialog boundary (`bandcampurl.*`, `bandcampurldialog.*`).
  - Network responses and Bandcamp HTML/JSON at the HTTP client and parser boundaries (`bandcampclient.*`, `bandcampparser.*`).
  - Persisted Fooyin `ExtraProperties` when reading transport state back from resident tracks (`bandcampfooyintrack.*`).
  - Persisted user settings when loading configuration (`bandcampsettings.*`).
- **Internal consumers trust producer contracts.** Once a value is parsed into a validated internal type or marked `Usable`, downstream layers (`Orchestrator`, `Resolver`, `Assembly`, `Post-Processors`, `Fooyin Track Projection`) must not re-parse URLs, re-clamp options, re-verify key uniqueness, or wrap internal callbacks/signals in defensive `try/catch` blocks.
- **Stop at the deciding boundary.** When an owning stage determines a terminal failure for the requested scope, return that structured failure immediately rather than deferring or synthesizing fallback errors downstream.

### Fooyin Host Seam Trust

- **Trust Fooyin's public C++ plugin contract.** Assume Fooyin's main-thread services (`MusicLibrary`, `PlaylistHandler`, `PlaylistInteractor`, `SettingsManager`) obey their API contracts, stay on their owning thread, and do not throw C++ exceptions from normal operations.
- **Guard only real lifecycle and user-action conditions:**
  - Use `QPointer` / shutdown checks where asynchronous operations may outlive a UI widget or plugin teardown.
  - Check user-driven state (e.g., whether a target playlist still exists or is writable, whether tracks are selected).
- **Do not test Fooyin itself.** Tests verify plugin behavior within its own boundaries; never write tests that simulate impossible Fooyin API misbehavior (e.g., throwing getters or bogus write counts).

### Internal Reliability & Host Safety

- **Never crash or block Fooyin.** Fooyin process stability takes precedence over completing an operation.
- **Bound external resources.** Enforce explicit limits on response bytes, parser nesting/sizes, redirects, in-flight requests, per-attempt deadlines, and a bounded retry budget.
- **Deterministic async lifetimes.** Guard `QObject::connect` lambdas with the true receiver lifetime, synchronize cross-thread state shared with the audio thread, and cancel/clean up child operations and dialogs deterministically on `shutdown()` and destruction.
- **Background-worker teardown.** Work that outlives the plugin object retains valid state and executable code until completion.
- **Explicit outcomes over exceptions.** Use typed result/outcome values (`ResolutionOutcome`) for expected failures. Contain exceptions only at external library or top-level host decoder entry points.

### Documentation Boundaries

- **`README.md` is strictly user-facing:** Written in plain language for end users. Covers what the plugin does, how to install a release bundle, and how to build it locally from source. Excludes internal design choices, implementation mechanics, CI/release workflows, and contributor policy.
- **`AGENTS.md` holds only durable engineering invariants:** Captures architectural boundaries and verification requirements that cannot be inferred from the code or build configurations. Concrete schemas, preset definitions, and file inventories live in the codebase itself.

---

## 2. Spec-First Development

This project uses OpenSpec with the custom `progressive-spec` preset. Prefer that workflow for behavior changes: record the requirement delta in an OpenSpec change before writing the code.

---

## 3. Testing & Verification

### Testing & Build Verification

- **Deterministic isolation vs. live smoke checks:** All behavioral, boundary, resilience, and failure-mode coverage belongs in the offline deterministic suite (`tests/deterministic/`) using synthetic responses at the HTTP boundary and contract-valid inputs at internal seams. The live suite (`tests/live/`, run via `ctest --preset tests-live`) is a non-gating happy-path smoke check against real Bandcamp pages solely to detect upstream format drift.
- **Verification gate:** Every code change must conform to `.clang-format` (`cmake --preset dev && cmake --build --preset format`, verified via `format-check`) and pass the sanitizer-instrumented deterministic suite:

```sh
cmake --preset tests-sanitize
cmake --build --preset tests-sanitize
ctest --preset tests-ci --output-on-failure
```
