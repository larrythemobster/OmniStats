# OBS streaming integration

OmniStats can serve independent browser-source widgets without displaying them in-game. The feature is disabled by default.

## Setup

1. Open Settings > More settings > Streaming and turn on **Enable streaming integration**.
2. Select the widget, playlist, layout, font, text size, background opacity and visible fields.
3. Optionally override individual colours. Theme colours remain live unless explicitly overridden in a copied URL.
4. Copy the same-PC URL into a new OBS Browser Source. For a second PC, enable LAN access and copy the URL for the gaming PC's private IPv4 address.
5. Start with 500 px width, 150 px height for ordinary statistic cards; 500 x 260 for the graph, 500 x 500 for the vertical 2v2 lobby, or 800 x 300 for the horizontal 2v2 lobby. Increase the height for more players, larger fonts or vertical statistics. Resize the scene item separately from the source's browser viewport.

All eight widgets are independent. Repeat these steps for each source. The copied URL preserves source appearance options; changing the builder options requires copying a new URL. The current OmniStats theme continues to update inherited colours and font roles automatically. Custom system font families must also be installed on a separate OBS PC, otherwise bundled fallbacks are used.

## Network and privacy

- Same-PC mode listens on IPv4 loopback only.
- LAN mode listens on IPv4 and rejects requests from non-private source addresses. Both PCs should be on the same trusted network; allow the app through Windows Firewall on Private networks only if needed.
- Do not forward the server port or publish the URLs. The source key grants read access to the streaming data. HTTP is not encrypted, so LAN access is intended for trusted networks, not public Wi-Fi or remote Internet use.
- Regenerating the key invalidates previously copied URLs. Disable integration to stop the listener.
- Browser previews use a separate local-only credential, valid for ten minutes or until another preview is opened. Permanent OBS source keys are not placed in preview URLs.
- Multiple private IPv4 addresses can appear, including virtual adapters and direct-link addresses. Choose the address reachable from the streaming PC.
- Global anonymous mode removes player names and platform labels from all lobby responses; individual sources can also opt into anonymity.
- Live match and lobby retain the last observed match between games, but clear on account change or when integration is disabled.
- The server exposes only selected widget fields; no account IDs, credentials, arbitrary files or mutation endpoints.

## Validation

Use the streaming unit tests and full offline CTest suite. Run the JavaScript tests with node --test tests/fixtures/streaming/test-overlay.mjs. The test-browser.html fixture also checks the widgets and computed styles in a real browser; open it with an isolated browser profile and inspect the body data-result attribute. The manual OBS fixture is opt-in via OMNISTATS_STREAM_CAPTURE_DIR, serves synthetic data, and exits on fixture-stop or after three minutes. The capture-obs.mjs script requires a disposable OBS profile with an authenticated local WebSocket server and a Node version with built-in WebSocket. It captures the actual OBS source output and exercises live refresh, custom colours and narrow/horizontal layouts. Do not run it against a production OBS scene collection.
