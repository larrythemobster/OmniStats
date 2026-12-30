# Privacy

OmniStats is a local-first Windows companion application for Rocket League. Telemetry is read from Rocket League's local loopback socket, and match history remains stored on your computer in `%APPDATA%\omnistats`.

## Network data flows

| Feature | Destination | Transmitted data | Default |
|---|---|---|---|
| **Startup diagnostics** | OmniStats service | App version, pseudonymous installation ID, and integration toggle states. Official builds only. No match data or player names. | Required in official builds (startup); absent in source builds |
| **Heartbeat** | OmniStats service | Diagnostic installation ID, app version, minutes the app was open and how many matches it saved, without match details. When signed in and reporting matches, the app also sends an access token, a device ID and a retry code. Sent hourly and at shutdown. | Required in official builds; absent in source builds |
| **Milestones** | OmniStats service | Installation ID, app version, and a predetermined name the first time a feature is used, an onboarding step is reached, or a Stats API setup problem occurs before the first connection. Official builds only. | Required in official builds; absent in source builds |
| **Match sharing prompt** | OmniStats service | First display and answer (accepted or declined), each with a separate random retry code. No account, device, installation or diagnostic ID, and no match data. | Automatic after privacy consent in official builds, even if you decline sharing |
| **Community polls** | OmniStats service | The app checks for polls and reports when you see one, even if you skip it. Each request includes a separate random poll installation ID. The service links views and votes to your account if signed in, or to that ID otherwise. Votes include your answer, optional comment, app version, sign-in and Pro status, and time. Staff can read comments. | Checks and views are automatic after consent in official builds. Voting and commenting are optional. |
| **Match summaries** | OmniStats service | Ranked match statistics, result, playlist, rank group, a shortened match ID hash and a random ID just for sharing. No player names, game account IDs or account credentials. The service deletes summaries after 180 days. | Opt-in |
| **Rank comparisons** | OmniStats service | Playlist and rank group. For Pro access the app sends an account token and device ID. For free access it sends only the sharing ID with the playlist and rank group, even when signed in. | Pro or recent match sharing |
| **Update checks** | `omnistats.org` | App version. Receives version metadata and announcements. The MSI is checked against its SHA-256 checksum and pinned Authenticode signature before installation. | Always on |
| **OmniStats rank lookup** | OmniStats service | Up to 8 player platform and account IDs per batch, sent with the signed-in access token. Tracked-account batches also request season reward progress. The service saves each player's rank changes and shows them to anyone who looks that player up. Opening Accounts requests the saved history of the accounts on the graph, and clicking a player's name requests theirs. Official builds only. | Opt-in |
| **Tournament schedules** | OmniStats service | Region code, device ID, and signed-in access token. Local ping-cache and match-log contents are not uploaded. Official builds only. | Enabled while signed in; can be disabled |
| **Tracker rank lookup** | Tracker Network | Lobby player public display names and platform identifiers. | Opt-in |
| **Replay uploads** | `ballchasing.com` | Rocket League `.replay` files containing match participant identities and gameplay data. | Opt-in |
| **Crash reports** | OmniStats service | Windows minidump, app version, and installation ID. May contain process memory. Official builds only. | Opt-in in official builds; absent in source builds |
| **Discord Rich Presence** | Discord (Local IPC) | Current match score and playlist status sent to the local Discord client. | Opt-in |

Discord Rich Presence uses the Social SDK's local desktop IPC mode. OmniStats does not request Discord OAuth authorization or store Discord access tokens for this integration. The setting remains optional; disabling it clears the application's presence.

The diagnostic installation ID is pseudonymous. If you claim a referral, the service links eligible signed-in heartbeats to your account and approved device to count qualifying matches. You do not have to share match summaries to claim a referral.

The server keeps each diagnostic ID and its first recorded startup date for long-term installation counts, even after individual startup records expire. This counts installations, not people. Clearing local identity data can generate a new ID.

The app retries unsent prompt reports for up to 7 days. The server stores a hash of each retry code separately from the three anonymous totals. Daily cleanup removes hashes older than 8 days. The totals do not expire. Declining the prompt leaves match sharing off.

## Local data storage

OmniStats stores local data in `%APPDATA%\omnistats`. Match history lives in `omnistats.db`, a SQLite database:

- **Match history:** Timestamps, arenas, scores, match outcomes, player platform IDs, names, MMR, and scoreboard statistics.
- **Match analytics:** Per-match gameplay data from the Stats API: ball-hit locations and speeds, goal locations, kickoff and possession summaries, stat-feed events per player, and boost and movement aggregates for you and your teammates.
- **Player notes:** Private scouting notes keyed by normalized platform account identity.
- **Tracked accounts:** Curated list of local and alt accounts with nicknames, cached playlist ranks and available season reward progress.
- **Season dates:** Cached season boundaries and their source for offline history.
- **Weekly backups:** Up to four copies of the database in `%APPDATA%\omnistats\backups`, plus the history replaced by your last two restores. Turn them off in Settings > Data & privacy. Deleting your history deletes them too.
- **Replay queue:** Local replay paths, upload status, and Ballchasing URLs.
- **Rank comparisons:** `match-summaries.json` keeps up to 20 recent games per game account, playlist and rank group. A hash of the game account ID separates players on this PC and stays local. If you share summaries, the app retries pending uploads for up to seven days. Turning sharing off cancels those uploads. Deleting match history also clears the local comparisons.
- **Configuration:** Stored in `config.json`. Account signing keys and tokens are encrypted using Windows DPAPI (`CryptProtectData`).

OmniStats does not upload your local database. Settings provides controls to export data (`%APPDATA%\omnistats\exports`), merge external databases, or delete history.

Automatic tournament-region detection reads Rocket League's `RegionCache.cache` and, if necessary, recent reservation-region fields in `Launch.log` locally. Only the selected region code is sent to the schedule API.

## Diagnostic logs and support bundles

- **Local logs:** Rotated on application startup. Up to 5 historical sessions (`omnistats_log.1.txt` through `omnistats_log.5.txt`) are retained. Player IDs, tokens, and credentials are redacted by default.
- **Support bundles:** Created only upon explicit user request via **Settings > Troubleshooting**. Bundles contain sanitized logs, configuration with secrets stripped, database row counts (no player data), and system environment details. Bundles are never transmitted automatically.

## Contact

For privacy questions or data deletion requests regarding optional accounts, visit the [OmniStats Discord](https://discord.gg/CxMYAR4aUz) or see the [privacy policy](https://omnistats.org/privacy).
