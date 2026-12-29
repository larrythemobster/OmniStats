# Architecture

OmniStats is a Windows companion for Rocket League, built with C++20, Direct3D 11, and RmlUi. It reads the game's local Stats API without DLL injection or game-memory access.

```mermaid
flowchart LR
    RL["Rocket League Stats API"] -->|TCP| SC["StatsClient"]
    SC -->|typed events| MB["SessionMailbox"]
    MB --> CORE["SessionCore"]
    CORE -->|telemetry events| RED["TelemetryReducer"]
    RED -->|state and effects| CORE
    CORE -->|live snapshots| LIVE["LiveMatchStore"]
    CORE --> FX["EffectRouter"]
    FX -->|rank requests| MMR["MmrService"]
    MMR -->|live and post-match replies| MB
    FX -->|queued writes| DB["SQLite"]
    FX -->|accepted history updates| HIST["History read models"]
    DB -->|async queries| HIST
    LIVE --> UI["RmlUiController"]
    HIST --> UI
    LIVE --> OBS["OBS streaming service"]
    HIST --> OBS
```

## Subsystem overview

| Subsystem | Location | Responsibility |
|---|---|---|
| Application | `src/main.cpp`, `src/app/` | Start the client, wire its services, and coordinate shutdown. |
| Stats API | `src/network/api/`, `src/network/telemetry/` | Read the TCP stream and decode JSON messages into typed events. |
| Session and match logic | `src/core/session/`, `src/core/reducer/`, `src/core/state/` | Process events, track the match and session, and publish live snapshots. |
| Effects | `src/core/effects/` | Dispatch persistence, rank requests, account updates, and Discord presence. |
| Ranks | `src/network/mmr/`, `src/core/game/` | Queue lookups, call rank providers, reconcile match ratings, and define playlist metadata and rank tiers. |
| Storage | `src/database/`, `src/database/repository/` | Manage SQLite, database jobs, migrations, history read models, and data transfer. |
| Settings and accounts | `src/core/config/`, `src/core/accounts/` | Persist settings, protect credentials, and manage tracked accounts. |
| Desktop UI | `src/ui/rml/`, `src/ui/window/`, `src/platform/` | Render views, widgets, and settings; manage the window and input. |
| Streaming | `src/ui/streaming/`, `src/network/streaming/` | Build widget snapshots and serve them to OBS browser sources. |
| Updater | `src/updater/` | Verify and install releases in a separate process. |

## Telemetry and session state

On the Stats API worker, `TelemetryParser` reads complete JSON messages from TCP. `StatsClient` posts the decoded events to `SessionMailbox`, which also receives rank replies, local identity changes, and session resets.

`SessionCore` processes mailbox messages in order on the session thread. `TelemetryReducer` updates match state and analytics using the event timestamp and returns effects without doing network or database I/O. `SessionCore` publishes changes through `LiveMatchStore`, and `EffectRouter` hands off the work those changes trigger.

The session thread owns mutable match and session state. The render thread reads immutable live snapshots and revisioned database read models. Session resets clear live totals without deleting saved matches or notes.

## Ratings and pending results

`MmrService` queues rank lookups and normalizes responses from its rank providers. It posts live and post-match replies back to the session thread. `SessionCore` uses `MmrReconciler` to compare playlist ratings and match counts and work out which matches a reply covers. Tracked account lookups return separately to `AccountManagerService` and do not change the live roster or session ratings.

`MatchRatingAttributions` stores a player's rating before and after an individual match. Each side can be pending, estimated, or observed. An observed side carries evidence that ties a provider sample to that point in the match sequence. If a sample covers several matches but does not establish every intermediate rating, the reconciler can estimate those points without marking them as observed. A match's rating change comes from its own two sides.

A match can be saved while its outcome or rating is still pending. Pending outcomes do not count as wins or losses. Later evidence can confirm an outcome or update a rating. A match keeps running after the player leaves it, so `SessionCore` asks for its rating once a minute for up to ten minutes. At startup, `SessionCore` reloads open rating work from SQLite and requests fresh rank data so reconciliation can continue after a restart.

## Storage and worker ownership

SQLite stores matches, sessions, analytics, notes, and tracked accounts. Settings are stored separately, and `SecretStore` protects credentials with Windows DPAPI.

`DatabaseManager` serializes writes through a mutex-protected connection and uses a read-only connection pool for file-backed databases. The `DatabaseJobQueue` worker runs queued writes and loads read models off the render thread. Repositories use supplied connections and do not own threads.

Recent games and lifetime MMR combine saved read models with updates the session core has already accepted. Those changes can appear while the corresponding database write is still queued. The render thread does not query SQLite directly.

The schema version is tracked in SQLite. Before upgrading an existing database, `Migrations` attempts to take a pre-migration snapshot. Each migration step is transactional, so a failed step leaves the previous step committed. If the database cannot be initialized, the app stops rather than running without persistence.

`TransferService` exports local data as CSV and JSON. For a database merge, it upgrades a temporary copy of the source and merges it into the active database in a transaction.

## Desktop UI and OBS

`RmlUiController` uses snapshot versions and data bindings to update persistent UI elements instead of rebuilding them for every telemetry event. Views, widgets, and settings pages share the Direct3D 11 backend. The same window can run as a transparent, click-through gameplay overlay or as a second-monitor dashboard. `InputManager` handles Windows shortcuts.

The optional streaming service builds snapshots from live state and a separate recent-games read model. Its HTTP server serves widget pages and token-protected JSON for OBS browser sources. Access is local by default, with optional LAN access. OBS requests read published snapshots without going through the render loop.

See the [build guide](BUILDING.md#editing-the-ui-without-rebuilding) for local UI iteration.

## Startup and shutdown

`App` initializes storage before starting the session and Stats API workers and entering the render loop. On exit it stops streaming and UI background work, then stops Stats API intake. It closes and drains the session mailbox before stopping the rank worker. Once the services that submit database work have stopped, it drains the database queue and shuts down the settings saver.

The separate updater verifies signed release manifests, refuses downgrades, and checks installer signatures before installation. See the [privacy guide](PRIVACY.md) for network destinations and transmitted data, and the [security policy](../.github/SECURITY.md) for vulnerability reporting and release verification.
