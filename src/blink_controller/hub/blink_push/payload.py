"""What a Blink push says, reduced to what the hub may see.

``payload_fields`` and ``classify`` are adapted from madmachinations/blink "Blink Live" (MIT, see
NOTICE), ``blink_live_client/push.py`` at commit ef2a7fd3963e69c965ffb5c419e6a08cb7d83179.
``reduce`` is new: the hub never receives the raw payload, only a fixed set of short fields, so nothing
that could hold a credential, an address or free text crosses the pipe.
"""

from __future__ import annotations

import json
from datetime import datetime
from typing import Any

from .proto import fields, integer, string

# Classes of push the hub cares about.
DOORBELL_PRESS = "doorbell_press"
CAMERA_MOTION = "camera_motion"

# Fields copied from the payload into the reduced record, all as short strings.
CAMERA_KEYS = ("network_id", "camera_id", "device_id", "serial", "camera_name", "type", "device_type")
RECEIPT_KEYS = ("return_receipt", "unique_id", "account_id", "tier")
SHORT = 64


def payload_fields(message: dict) -> dict:
    """Flatten the JSON wrappers used by Blink, retaining original app fields."""
    app = {}
    for entry in message.get(7, []):
        data = fields(entry)
        app[string(data, 1)] = string(data, 2)
    payload = {}
    for value in [
        *message.get(21, []),
        *(app.get(key) for key in ("data", "payload", "message", "notification")),
    ]:
        if not value:
            continue
        try:
            data = json.loads(value)
        except (ValueError, TypeError):
            continue
        if isinstance(data, dict):
            payload.update(data)
    payload.update(app)
    envelope_category = string(message, 5)
    if envelope_category in ("media", "motion"):
        payload.setdefault("category", envelope_category)
    return payload


def classify(payload: dict) -> str | None:
    category = payload.get("category", "")
    event_type = payload.get("event_type", "")
    if not isinstance(category, str) or not isinstance(event_type, str):
        return None
    category, event_type = category.strip().lower(), event_type.strip().lower()
    if category == "media" and event_type == "button_press":
        return DOORBELL_PRESS
    if (
        event_type == "pir"
        or (category == "media" and event_type == "cv_motion")
        or (category == "motion" and event_type in ("cloud_motion", "cam2sm_motion"))
    ):
        return CAMERA_MOTION
    return None


def _short(value: Any) -> str | None:
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (str, int)):
        text = str(value).strip()
        return text[:SHORT] if text else None
    return None


def sent_time(message: dict, payload: dict) -> float | None:
    """When Blink or Google stamped the push, epoch seconds: the MCS envelope's time, else the payload's ``created_at``."""
    sent = integer(message, 18) / 1000
    if sent:
        return sent
    created = payload.get("created_at")
    if isinstance(created, str):
        try:
            parsed = datetime.fromisoformat(created.replace("Z", "+00:00"))
        except ValueError:
            return None
        if parsed.tzinfo:
            return parsed.timestamp()
    return None


def reduce(payload: dict, message: dict) -> dict[str, Any]:
    """The fixed set of fields the hub gets about one push."""
    camera = {key: v for key in CAMERA_KEYS if (v := _short(payload.get(key))) is not None}
    receipt = {key: str(payload[key])[:200] for key in RECEIPT_KEYS if key in payload and _short(payload[key]) is not None}
    return {
        "category": _short(payload.get("category")) or "",
        "event_type": _short(payload.get("event_type")) or "",
        "kind": classify(payload),
        "sent": sent_time(message, payload),
        "camera": camera,
        "account_id": receipt.get("account_id"),
        "tier": receipt.get("tier"),
        "receipt": receipt if str(payload.get("return_receipt", "")).lower() in ("1", "true", "yes") and receipt.get("unique_id") else None,
    }
