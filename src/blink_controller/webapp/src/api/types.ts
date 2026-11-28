// Types the app uses. Generated from the contract where it has a schema; hand-written where the
// contract says only "an object" (most web responses are `additionalProperties: true`, a hub gap
// listed in webapp/README.md). The hand-written shapes follow hub/blink_hub/api_web.py, events.py,
// devices.py and api_common.py.

import type { components as Web } from './generated/web-api';
import type { components as Ws } from './generated/ws-messages';
import type { components as Cfg } from './generated/config';

// ---- from the contract ---------------------------------------------------------------------------

export type Me = Web['schemas']['Me'];
export type Role = Me['role'];
export type BlinkState = Me['blink'];
export type EventPatch = Web['schemas']['EventPatch'];
export type NewDevice = Web['schemas']['NewDevice'];
export type DeviceCmd = Web['schemas']['DeviceCmd'];
export type DeviceOp = DeviceCmd['op'];
export type SecretValue = Web['schemas']['SecretValue'];
export type LoginComplete = Web['schemas']['LoginComplete'];
/** GET /timeline: typed in the contract (a real response model on the hub). */
export type TimelineResponse = Web['schemas']['TimelineResponse'];
export type TimelineEvent = Web['schemas']['TimelineEvent'];
/** GET /export/plan (typed in the contract). */
export type ExportPlan = Web['schemas']['ExportPlan'];
export type ExportFile = Web['schemas']['ExportFile'];
export type ExportLog = Web['schemas']['ExportLog'];
/** GET /health: the health watch (typed in the contract). */
export type HealthResponse = Web['schemas']['HealthResponse'];
export type HealthCheck = Web['schemas']['HealthCheck'];
export type HealthLevel = HealthCheck['level'];
/** GET /audit (typed in the contract; admin only). */
export type AuditPage = Web['schemas']['AuditPage'];
export type AuditRow = Web['schemas']['AuditRow'];

export type HubMessage = Ws['schemas']['HubToWeb'];
export type HubMessageType = HubMessage['t'];
export type MessageOf<T extends HubMessageType> = Extract<HubMessage, { t: T }>;
/** A display's heartbeat (the hub stores it without "t"). Not Omit<>: the type has an index signature. */
export type StatusFigures = Ws['schemas']['StatusMsg'];
export type UsbState = Ws['schemas']['UsbFigures']['state'];

export type AlertMessage = MessageOf<'alert'>;
export type DoorbellMessage = MessageOf<'doorbell'>;
export type HealthMessage = MessageOf<'health'>;

export type ConfigDoc = Cfg['schemas']['ConfigDoc'];
export type CameraCfg = Cfg['schemas']['CameraCfg'];
export type AlertRuleCfg = Cfg['schemas']['AlertRuleCfg'];
export type AlertTargetCfg = Cfg['schemas']['AlertTargetCfg'];
export type ScheduleWindow = Cfg['schemas']['ScheduleWindow'];
export type EspAlertsCfg = Cfg['schemas']['EspAlertsCfg'];
export type AlertLabel = AlertRuleCfg['labels'][number];
export type PersonCfg = Cfg['schemas']['PersonCfg'];

// ---- hand-written: free-form in the contract -------------------------------------------------------

export type Severity = 'alert' | 'detection';
export type EventKind = 'motion' | 'doorbell' | 'system';

/** GET /cameras item (api_common.camera_list, for_web=True). */
export interface Camera {
  id: string;
  name: string;
  type: 'camera' | 'doorbell';
  order: number;
  visible: boolean;
  online: boolean | null;
  battery: string | null;
  last_motion: number | null;
  still_etag: string | null;
  still_ts: number | null;
  still_source: 'clip' | 'snapshot' | null;
  blink_name: string;
  last_motion_iso: string | null;
  /** Events this user has not read (per caller). */
  unreviewed: number;
  /** The newest alert fired for this camera in the last 24 h (N1a). Absent from older hubs. */
  last_alert?: LastAlert | null;
  /** Blink's armed state; null = unknown. Absent from older hubs. */
  armed?: boolean | null;
  /** Tile-highlight seconds (0 = off): doorbell press, immediate movement from push, fresh clip. Absent from older hubs. */
  hl?: { bell_s: number; mov_s: number; clip_s: number };
  still: {
    id: string;
    etag: string;
    ts: number;
    taken_at: string | null;
    source: 'clip' | 'snapshot';
    width: number | null;
    height: number | null;
    event: string | null;
    url: string;
  } | null;
}

export interface LastAlert {
  event: string;
  ts: number;
  label: string | null;
  title: string | null;
}

export interface CamerasResponse {
  cameras: Camera[];
  blink: BlinkState;
}

export interface EventClip {
  path: string;
  bytes: number | null;
  duration_s: number | null;
  codec: string | null;
  width: number | null;
  height: number | null;
  has_audio: boolean;
  sha256: string | null;
  url: string;
  network_path: string | null;
}

export interface EventStill {
  id: string;
  t_s: number | null;
  role: string | null;
  width: number | null;
  height: number | null;
  url: string;
}

/** One event (events.EventStore.to_api). */
export interface HubEvent {
  id: string;
  kind: EventKind;
  camera_id: string | null;
  source: string;
  ts: number;
  start: string | null;
  end: string | null;
  /** Start in the hub's zone, ISO 8601 with offset, e.g. 2026-11-20T00:30:00+10:00. */
  start_local: string | null;
  clip: EventClip | null;
  stills: EventStill[];
  thumb_url: string | null;
  /** The detector's record (hub detect.analysis_dict); read it with lib/alerts.parseAnalysis. */
  analysis: unknown;
  /** What the detector saw, one entry per kind. Absent from older hubs. */
  labels?: EventLabel[];
  severity: Severity | null;
  /** What the alert rules did with this event, fired or held back. Absent from older hubs. */
  notifications?: EventNotification[];
  reviewed: boolean;
  reviewed_by: string[];
  /** reviewed_by with display names from system.people (newer hubs). */
  reviewed_by_names?: string[];
  /** True when this user has not read it; null for system events and old hubs. */
  unread?: boolean | null;
  retain_until: string | null;
  pinned: boolean;
  code: string | null;
  message: string | null;
  data: Record<string, unknown>;
}

export interface EventLabel {
  label: AlertLabel;
  score: number;
  frames: number;
}

export type DeliveryState = 'pending' | 'retry' | 'sent' | 'failed' | 'gave_up' | string;

export interface AlertDelivery {
  target: string;
  state: DeliveryState;
  attempts?: number;
  error?: string | null;
  at?: number | null;
  due?: number | null;
  /** "picture": a doorbell press's picture follow-up (absent = the alert itself). */
  kind?: string;
}

/** Why a matched rule did not announce: backlog, snoozed, press_dedupe, cooldown, cooldown_global, rate_limit. */
export type HoldReason = 'backlog' | 'snoozed' | 'press_dedupe' | 'cooldown' | 'cooldown_global' | 'rate_limit' | string;

export interface EventNotification {
  rule: string;
  fired: boolean;
  reason: HoldReason | null;
  title: string;
  label: string | null;
  at: number;
  deliveries: AlertDelivery[];
}

/** GET /alerts item. */
export interface AlertRecord {
  id: number;
  event: string;
  rule: string;
  camera: string | null;
  ts: number;
  created: number;
  fired: boolean;
  reason: HoldReason | null;
  label: string | null;
  title: string;
  still: string | null;
  deliveries: AlertDelivery[];
  next_retry: number | null;
}

export interface AlertsPage {
  alerts: AlertRecord[];
  next: number | null;
}

export interface Snooze {
  scope: string;
  until: number;
  by: string;
  /** The display name from system.people, else the sign-in name. */
  by_name?: string;
  at: number;
}

export interface DetectorState {
  state: 'ready' | 'idle' | 'unavailable' | string;
  reason: string | null;
  detector?: string;
  opencv?: unknown;
  calls?: number;
  failures?: number;
  restarts?: number;
  last_ms?: number | null;
  last_error?: string | null;
  [key: string]: unknown;
}

/** GET /alerts/state. */
export interface AlertsState {
  /** Unread events with severity alert, for this user: the nav badge. */
  unread: number;
  unread_events: number;
  read_before: number;
  snoozes: Snooze[];
  detector: DetectorState;
  targets: { name: string; enabled: boolean; secret_set: boolean }[];
  rate: { max_per_hour: number; sent_last_hour: number; limited: boolean };
}

export interface MarkAllResult {
  read_before: number;
  unread: number;
  unread_alerts: number;
}

export interface TargetTestResult {
  ok: boolean;
  error: string | null;
}

export interface EventsPage {
  events: HubEvent[];
  next_cursor: string | null;
}

export interface DeviceHealth {
  sd_ok?: boolean | null;
  free_mb?: number | null;
  low_space?: boolean;
  usb_state?: string | null;
  pending?: number | null;
}

/** A display (devices.DeviceRegistry.to_api). */
export interface Device {
  id: string;
  name: string;
  online: boolean;
  connected: boolean;
  last_seen: string | null;
  last_seen_ts: number | null;
  registered_at: string | null;
  ip: string | null;
  firmware: string | null;
  hardware: string | null;
  reset_reason: string | null;
  caps: Record<string, unknown>;
  /** The display's last heartbeat as it sent it (may carry more fields from newer firmware). */
  status: Partial<StatusFigures> | null;
  status_at: string | null;
  health: DeviceHealth;
  cmd_results: { id: number; ok: boolean; detail: string; at: number }[];
}

export interface DevicesResponse {
  devices: Device[];
}

export interface DeviceWithKey {
  device: Device | null;
  key: string;
}

export interface ConfigRejection {
  at: number;
  source: string;
  errors: { loc: string; msg: string; type?: string }[];
}

/** GET /system `push` (hub push.PushService.describe): Blink push events, spike H4. Never holds a token or an id. */
export interface PushDescription {
  state: 'off' | 'registering' | 'connected' | 'reconnecting' | 'error';
  detail: string;
  switches: { config: boolean; env: boolean };
  since: number | null;
  bound: boolean | null;
  last_push_age_s: number | null;
  counts: {
    doorbell_press: number;
    camera_motion: number;
    deduped: number;
    redelivered: number;
    /** Quiet `motion` messages sent to the tiles, and those held back (older hubs omit these four). */
    motion_sent?: number;
    motion_rate_limited?: number;
    motion_after_press?: number;
    motion_off?: number;
    acked: number;
    ack_failed: number;
    other: Record<string, number>;
    rejected: Record<string, number>;
  };
  client_id: { setting: string; used: string | null; header_shape: string | null; account_shape: string | null; same: boolean | null };
  recent: { at: number; kind: string; camera: string | null; age_s: number | null; outcome: string }[];
}

export interface SystemInfo {
  hub: {
    version: string;
    started_at: string | null;
    uptime_s: number;
    python: string;
    ffmpeg: string | null;
    ffprobe: string | null;
  };
  time: { now: number; utc: string; local: string; timezone: string; tz_posix: string };
  share: {
    network_path: string | null;
    total_bytes: number | null;
    free_bytes: number | null;
    library_bytes: number;
    cap_bytes: number;
    clips: number;
    events: number;
    last_clip_at: string | null;
    last_sweep: Record<string, unknown> | null;
  };
  /** Where /share and /data really are (hub mounts.py). Absent from older hubs. */
  storage?: { share: StoragePlace; data: StoragePlace; required: boolean };
  ingest: { partial: number; rejected: number; stills_failed: number };
  pipeline: { queued: number; processed: number; stages: string[] };
  blink: BlinkDescription;
  /** Absent from hubs older than spike H4. */
  push?: PushDescription;
  devices: Device[];
  config: { version: number; etag: string; rejection: ConfigRejection | null };
  sockets: { devices: number; web: number };
}

/** GET /blink (blink_cloud.CloudBlink.describe). Only `state` and `caps` without a Blink client. */
export interface StoragePlace {
  path: string;
  known: boolean;
  own_mount: boolean;
  mount: { point: string; root: string; fstype: string; source: string } | null;
}

export interface BlinkDescription {
  state: BlinkState;
  caps: Record<string, boolean>;
  signed_in?: boolean;
  /** "client" or "account" while Blink wants a PIN, else null. */
  verification?: string | null;
  detail?: string;
  sign_in_pending?: boolean;
  status_read_at?: string | null;
  cameras?: { name: string; kind: string; online: boolean; battery: string | null }[];
  sync_modules?: { name: string; online: boolean | null; local_storage: string | null }[];
  sign_ins_left_this_hour?: number;
  [key: string]: unknown;
}

export interface SweepReport {
  at: number;
  by_age: number;
  by_size: number;
  freed_bytes: number;
  [key: string]: unknown;
}

export interface ConfigBody {
  etag: string;
  version: number;
  config: ConfigDoc;
  rejection: ConfigRejection | null;
}

export interface ConfigVersion {
  version: number;
  saved_at: number;
  bytes: number;
  current: boolean;
}

export interface SecretsList {
  names: string[];
  missing: string[];
}

/** The hub's error shape: {"error": <word>, "detail": <text>, ...}. */
export interface ApiErrorBody {
  error?: string;
  detail?: unknown;
  errors?: { loc: string; msg: string; type?: string }[];
  etag?: string;
  blink?: BlinkState;
  [key: string]: unknown;
}

/** A JSON Schema node as the config schema uses it (draft 2020-12, from Pydantic). */
export interface JsonSchema {
  $ref?: string;
  $defs?: Record<string, JsonSchema>;
  type?: string | string[];
  title?: string;
  description?: string;
  default?: unknown;
  enum?: unknown[];
  const?: unknown;
  properties?: Record<string, JsonSchema>;
  patternProperties?: Record<string, JsonSchema>;
  additionalProperties?: boolean | JsonSchema;
  required?: string[];
  items?: JsonSchema;
  prefixItems?: JsonSchema[];
  anyOf?: JsonSchema[];
  oneOf?: JsonSchema[];
  minimum?: number;
  maximum?: number;
  exclusiveMinimum?: number;
  exclusiveMaximum?: number;
  minLength?: number;
  maxLength?: number;
  pattern?: string;
  minItems?: number;
  maxItems?: number;
  [key: string]: unknown;
}
