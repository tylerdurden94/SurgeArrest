# Release history

## Unreleased

- Deliver ON or OFF on the first available fetch. Check state after
  acknowledgement or after 2.5 seconds of silence. Only honor a repeat
  ON after a missing acknowledgement if a fresh reply proves OFF.
- Retry failed TCP connections after 0.5, 1.5 and then 3 seconds.
- Shorten the wait for a follow-up fetch to 300 ms. Retry a failed
  notification after 500 ms.
- Keep a failed maintenance connection from delaying a pending request
  until the next session.
- Run LAN registration in a separate task so slow requests no longer block
  the strip's callbacks or the hub API.
- Send one maintenance PUT after a successful exchange. Retire the session
  after 30 seconds without callbacks and start fresh on the next request.
- Cancel pending controls on failed confirmation. During the following
  three seconds, commands
  and refreshes return HTTP 503. The bridge never replays cancelled requests.

## v0.1.1 beta — 2026-11-28

- Serialize strip writes and send each fetched power command once. Wait for
  an authenticated acknowledgement before requesting state, with a bounded
  read fallback when the acknowledgement is missing.
- Stop idle registrations and 30-second polling. A parent Refresh requests
  all six controls, and a child Refresh requests its own control.
- Space fresh LAN sessions and retry busy or missing readbacks within the
  request deadline.
- Add token-protected, bounded protocol history and a temporary diagnostic pause.
- Add firmware regression coverage for acknowledged writes, missing callbacks,
  and a strip that handshakes without fetching commands.

## v0.1.0 beta — 2026-10-23

- Standalone SurgeArrest ESP32 firmware for APC PH6U4X32W.
- Three outlet controls, two USB charger groups, and strip LED control.
- Parent strip plus six child devices in SmartThings using standard capabilities.
- Separate SurgeArrest mDNS discovery and public driver package identity.
- Private one-time LAN-key capture, USB Wi-Fi/key provisioning, and random bridge token.
- Authenticated observed state, bounded delivery retries, request replacement,
  and unknown-state handling retained from the tested APC integration.
- Beginner, driver, API, troubleshooting, validation, and publishing guides.
- Shared community channel and source/build/test workflow.

The standalone wrapper/setup path has not been validated end to end on a new
physical board and another hub. Earlier hardware tests cover the APC core and
driver in the original integration. A prior strip session stall required a
strip power cycle; its cause remains unresolved. This release remains beta.
