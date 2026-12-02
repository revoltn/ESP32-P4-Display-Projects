# Spike H5: what Pangolin forwards

The hub will take the signed-in user's name and role from headers that Pangolin adds
(`Remote-User`, `Remote-Email`, `Remote-Name`, `Remote-Role`). This spike answers three questions
before the hub's login code is trusted (technical approach 5.11, requirements NFR-SEC-02):

1. If a browser sends those headers itself, does Pangolin remove or overwrite them?
2. From which address do proxied requests reach an app on the home server? That address goes into the hub's
   `trusted_proxies`. It depends on where Pangolin's tunnel client (Newt) runs.
3. How does `Remote-Role` look for a user with more than one role?

It takes about 15 minutes and changes nothing permanent.

## What is here

| File | Purpose |
|---|---|
| `echo_server.py` | A small web server (Python standard library only) that reports the address a request came from and every header it carried. Its page at `/` runs the forged-header tests in the browser |
| `compose.yaml` | Runs it in a container on port 8099 |
| `probe_direct.py` | Sends forged headers straight to the server, around the proxy |
| `test_echo.py` | Tests for the two scripts (`python -m unittest test_echo -v`) |
| `REPORT_TEMPLATE.md` | Where to write the result |

Cookie, authorisation and token header values are replaced by their length before anything is
shown, so the report is safe to paste.

## Steps

1. **Start the echo server on the home server.** Copy this folder there and run `docker compose up -d`.
2. **Add a temporary resource in Pangolin** pointing at `http://<the server's address>:8099`, with
   sign-in required and header forwarding on, under any spare host name.
3. **Open that host name in a browser**, sign in, and press **Run tests**. Read the table:
   - T1 should show the four identity headers with your own details.
   - T2, T3 and T4 send forged identity headers. Green means the forged values never reached the
     app. Red means they did.
   - T5 is for the record: what the forwarding headers look like.
   - Below the table: the address the app saw. Write it down.
4. **Copy the report box** into `REPORT_TEMPLATE.md`.
5. **If you have a user with two roles**, sign in as that user, run again and note the
   `Remote-Role` value.
6. **Test around the proxy.** From a PC on the home network:
   `python probe_direct.py http://<the server's address>:8099`. It prints the address the app saw and
   the forged headers that arrived.
7. **Clean up.** `docker compose down`, and delete the temporary resource in Pangolin.

## Reading the result

| Outcome | Meaning for the hub |
|---|---|
| T2-T4 green | Pangolin strips or overwrites client-sent identity headers. The address check is a second line of defence |
| Any of T2-T4 red | The address check alone cannot help, because the forged request does come from the proxy. The hub must then take only the last (or first) value of each header, whichever position Pangolin writes, and the design needs a note. Report it before M2 |
| T3 red only | Pangolin passes the underscore spelling through. The hub matches header names exactly (hyphen form only), which already ignores it; confirm that in the hub's tests |
| Step 6 shows forged headers arriving | Expected for this test server. The real hub does not publish its web port on the LAN, and rejects identity headers from any address that is not in `trusted_proxies` |

## Status

Written and tested on a PC only: the server and the direct probe pass their tests, and the page's
script passes a syntax check. The page has not been opened in a browser and nothing here has been
run against Pangolin yet.
