# Local API v1

The ESP32 serves HTTP on port 80, advertises `_surgearrest._tcp.local`, and
accepts strip callbacks on port 8080. All hub API requests use port 80. IPv4
discovery identifies the board by its MAC-derived bridge ID.

| Request | Authentication | Result |
| --- | --- | --- |
| `GET /v1/info` | None | `apiVersion`, `bridgeId`, firmware identifier, configured flag, supported switch names; no token or LAN key |
| `GET /v1/apc` | `X-APC-Token` | Strip session status, observations, command states, and diagnostics |
| `POST /v1/apc/refresh` | `X-APC-Token` | Queues a full snapshot. Pass `?property={property}` for a single control. HTTP 202 means the read is queued. |
| `POST /v1/apc/{property}/on` | `X-APC-Token` | Queues an absolute On request |
| `POST /v1/apc/{property}/off` | `X-APC-Token` | Queues an absolute Off request |

Properties: `outlet1`, `outlet2`, `outlet3`, `usb_charger1`, `usb_charger2`, `led`.
Only these names and the exact `on` / `off` actions are accepted.
Missing/incorrect authentication returns 401. Unsupported actions return 400;
other methods/paths return 404. Writes do not require a request body.

The status object includes `switches` (booleans or `null`), `commands` (request
ID, target, phase, and attempt count), and `diagnostics` (registration status,
key exchanges, callback errors, and last error). `connected` requires a session
with recent command or callback traffic. It can be false during normal idle
operation. Strip observations expire after 90 seconds.

## Command handling in the development firmware

HTTP 202 means the bridge accepted the request. It first reads the requested
control. An up-to-date matching state completes the request without switching.
Identical pending requests share one deadline. The bridge clears the old
reading when it sends a write and requires a fresh observation to confirm it.

The strip has six seconds to answer a state check. Once the bridge accepts
that answer, the strip has six seconds to fetch the corresponding write.
If the strip does not fetch the next command within 300 ms, the bridge
sends a notification. A transport failure allows one quick retry.

If both TCP connections fail before a write is fetched, the bridge discards
the check, waits three seconds and requests a fresh reading. This recovery
is allowed once per command within the original 45-second deadline. The
bridge skips the write if the new reading already matches the target.
It never retries a fetched write.

If a state check or its authorization expires, a write receives
no acknowledgement within ten seconds, or an acknowledged write cannot be
confirmed, the bridge cancels remaining work across the strip. Pending
commands become `unconfirmed`. Commands and refreshes return HTTP 503 for
30 seconds. The bridge drops cancelled requests and does not replay them
when the cooldown ends. Some controls in a routine may already have switched.
Check the actual state before submitting another request.

After a successful exchange the bridge sends one maintenance PUT with
`notify=0` after ten quiet seconds. It retires the session after 30 seconds
without a callback. The next request starts a new session. A successful
registration by itself does not confirm strip state.

## Diagnostics and setup

The current source also provides token-protected `GET /v1/apc/diagnostics` and
`GET /v1/apc/diagnostics/incident` for recent events and the first captured
failure. Pass `?after={eventNumber}&limit=16` to page through the records.
`POST /v1/apc/pause?seconds={seconds}` temporarily suspends strip traffic and
clears pending work. Use a value from 1 to 900. `POST /v1/apc/resume` ends the
pause early and queues a fresh snapshot.

The `/local_lan` endpoints implement the strip’s Ayla callback protocol. Their
source IP is restricted to the configured strip. Encrypted datapoints require
a valid signature. These are not user control APIs and do not use the bridge
token. Do not expose either HTTP port to the internet.

USB setup accepts `HELLO`, `NETWORK_CONFIG|` followed by a JSON object with
`ssid` and `password`, `APC_CONFIG|IP|KEY_ID|LAN_KEY|BRIDGE_TOKEN`, and `RESTART`.
USB messages must end with a newline and are acknowledged without echoing
secrets. Use the supplied helper instead of entering secrets in a terminal
command or shell history.
