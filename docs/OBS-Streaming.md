# OBS streaming integration

OmniStats can serve independent browser-source widgets without displaying them in-game. The feature is disabled by default.

## Setup

1. Open Settings > More settings > Streaming and turn on **Enable streaming integration**.
2. Select the widget, playlist, layout, font, text size, background opacity and visible fields.
3. Optionally override individual colours. Theme colours remain live unless explicitly overridden in a copied URL.
4. Copy the same-PC URL into a new OBS Browser Source. For a second PC, enable LAN access and copy the URL for the gaming PC's private IPv4 address.
5. In the Browser Source properties, enter the **Width** and **Height** shown next to **Copy URL**. Dragging a corner of the scene item scales the picture but won't reveal a clipped footer or a second row.
6. Check a preview before going live. Try a bright arena and a dark menu. If labels disappear into the game, raise **Background opacity** or change your text and graph colours.

### Starting sizes

These are browser pixels for the free widgets with the title, footer, default fonts, 16 px text and all statistics visible. Use the estimate in Streaming for other settings.

| Widget | Width | Height |
| --- | ---: | ---: |
| Live match | 500 | 180 |
| Session statistics, Session MMR or Session streak | 500 | 150 |
| Current rank | 500 | 140 |
| Recent games, up to 20 results | 500 | 150 |
| MMR graph | 500 | 260 |
| Lobby ranks, vertical 2v2 | 500 | 480 |
| Lobby ranks, horizontal 2v2 | 800 | 280 |

The lobby estimate uses the selected playlist's usual team size. Follow current playlist and modes with no fixed size allow for four players per team. Check the player count next to the estimate if you show ranks from a different playlist. Extra players, wide custom fonts or longer labels may need more room. For horizontal 2v2 at 24 px, start at 1060 x 350 so the teams stay side by side.

The Live match card marks the last score **Final**, even if you hide its title. The clock can still show overtime, such as `+10:05`. Lobby ranks clear when the match ends.

All eight widgets are independent. Repeat these steps for each source. The copied URL preserves source appearance options; changing the builder options requires copying a new URL. The current OmniStats theme continues to update inherited colours and font roles automatically. Custom system font families must also be installed on a separate OBS PC, otherwise bundled fallbacks are used.

## Network and privacy

- Same-PC mode listens on IPv4 loopback only.
- LAN mode listens on IPv4 and rejects requests from non-private source addresses. Both PCs should be on the same trusted network; allow the app through Windows Firewall on Private networks only if needed.
- Keep the whole URL private. Don't show Browser Source properties on stream or post the URL in a screenshot. Anyone with the permanent key and network access can read every streaming widget, including fields hidden in one scene. Never forward the port. HTTP is unencrypted, so only use LAN access on a trusted network.
- Regenerating the key invalidates previously copied URLs. Disable integration to stop the listener.
- Browser previews use a separate local-only credential, valid for ten minutes or until another preview is opened. Permanent OBS source keys are not placed in preview URLs.
- Multiple private IPv4 addresses can appear, including virtual adapters and direct-link addresses. Choose the address reachable from the streaming PC.
- Turn on **Hide player names in OBS** to remove names and platform labels from every lobby response. **Hide names in this source** only affects that URL. Check the lobby in Preview before going live. Neither option changes exports or shared links.
- Changing accounts or disabling streaming clears the retained match. The streaming API omits account IDs and credentials.
- Visible sources check for updates every 750 ms. When the browser reports a source as hidden, it clears the widget and stops polling. Showing it again requests fresh data.

## Validation

Use the streaming unit tests and full offline CTest suite. Run the JavaScript tests with node --test tests/fixtures/streaming/test-overlay.mjs. The test-browser.html fixture also checks the widgets and computed styles in a real browser; open it with an isolated browser profile and inspect the body data-result attribute. The manual OBS fixture is opt-in via OMNISTATS_STREAM_CAPTURE_DIR, serves synthetic data, and exits on fixture-stop or after three minutes. The capture-obs.mjs script requires a disposable OBS profile with an authenticated local WebSocket server and a Node version with built-in WebSocket. It captures the actual OBS source output and exercises live refresh, custom colours and narrow/horizontal layouts. Do not run it against a production OBS scene collection.
