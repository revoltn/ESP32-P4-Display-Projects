"""Blink's push channel (spike H4): a child process that talks only to Google.

The hub starts ``python -m blink_push`` only when both push switches are on (``system.push_events`` in
the configuration and ``BLINK_HUB_PUSH=1`` in the environment). The child

1. registers with Firebase as the Blink Android app's public identifiers (a Firebase installation, an
   Android check-in, an FCM registration token),
2. holds a connection to Google's push service (MCS) with heartbeats and back-off,
3. reports what it learns to the hub over its stdout in length-prefixed JSON (``wire.py``, the same
   framing as the detector's worker): the registration token, status changes, and each push in a
   reduced, whitelisted form.

It never talks to Blink: the one call that binds the token to the hub's own Blink sign-in, and the
receipts Blink asks for, are made by the hub with its own client (``blink_hub/push.py``). It imports
nothing from ``blink_hub``. Its state (installation, Android and FCM credentials, recent push ids) is
kept in one owner-only file in the folder the hub gives it; nothing of it is logged.

Adapted from madmachinations/blink "Blink Live" (MIT), see ``NOTICE``.
"""

PROTOCOL = 1
