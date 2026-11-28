# Spike H5 report: Pangolin header forwarding

Date:
Pangolin version:
Where the tunnel client (Newt) runs:

## Results

| Question | Answer |
|---|---|
| Address the app saw for proxied requests (goes into `trusted_proxies`) | |
| T1: identity headers present with the right values? | |
| T2: forged `Remote-*` reached the app? | |
| T3: forged underscore spelling reached the app? | |
| T4: forged lower-case spelling reached the app? | |
| T5: what `X-Forwarded-For` and `X-Real-IP` looked like | |
| `Remote-Role` for a user with two roles (exact text) | |
| Direct probe: address seen, and did forged headers arrive? | |

## Report box from the page

```json

```

## Direct probe output

```

```

## Conclusion

- `trusted_proxies` value for the hub:
- Anything the hub design must change:
