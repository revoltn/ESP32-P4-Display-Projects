import type { AlertRecord, AlertRuleCfg, AlertsState, Camera, ConfigBody, HubEvent, Me } from '../api/types';

export const BNE = 'Australia/Brisbane';

export function me(role: 'admin' | 'family' | 'viewer', overrides: Partial<Me> = {}): Me {
  return {
    user: role === 'admin' ? 'alex' : role === 'family' ? 'fay' : 'kim',
    name: role === 'admin' ? 'Alex' : role === 'family' ? 'Fay' : 'Kim',
    email: null,
    role,
    break_glass: false,
    timezone: BNE,
    public_url: '',
    hub_version: '0.1.0',
    blink: 'not_configured',
    caps: { snapshot: false, live: false, talk: false, arm: false },
    live_doorbell_s: 60,
    ...overrides,
  };
}

let seq = 0;

export function event(overrides: Partial<HubEvent> = {}): HubEvent {
  seq++;
  const ts = overrides.ts ?? Date.parse('2026-11-19T14:30:00Z') / 1000;
  return {
    id: `ev${String(seq).padStart(4, '0')}`,
    kind: 'motion',
    camera_id: 'front',
    source: 'clip',
    ts,
    start: new Date(ts * 1000).toISOString().replace('.000', ''),
    end: null,
    start_local: null,
    clip: {
      path: 'clips/front/2026/11/20/front_2026-11-20_00-30-00.mp4',
      bytes: 300_000,
      duration_s: 4,
      codec: 'h264',
      width: 640,
      height: 360,
      has_audio: true,
      sha256: 'x',
      url: '/api/v1/events/x/clip',
      network_path: null,
    },
    stills: [],
    thumb_url: null,
    analysis: null,
    labels: [],
    severity: 'detection',
    notifications: [],
    unread: null,
    reviewed: false,
    reviewed_by: [],
    retain_until: '2026-11-29',
    pinned: false,
    code: null,
    message: null,
    data: {},
    ...overrides,
  };
}

export function camera(id: string, name: string, overrides: Partial<Camera> = {}): Camera {
  return {
    id,
    name,
    type: 'camera',
    order: 1,
    visible: true,
    online: null,
    battery: null,
    last_motion: null,
    still_etag: null,
    still_ts: null,
    still_source: null,
    blink_name: name,
    last_motion_iso: null,
    unreviewed: 0,
    last_alert: null,
    armed: null,
    hl: { bell_s: overrides.type === 'doorbell' ? 30 : 0, mov_s: 30, clip_s: 30 },
    still: null,
    ...overrides,
  };
}

export function configBody(etag: string, version: number, patch: (doc: ConfigBody['config']) => void = () => undefined): ConfigBody {
  const config = {
    version,
    system: {
      timezone: BNE,
      share_network_path: '',
      cameras: [{ id: 'front', name: 'Front', blink_name: 'Front', type: 'camera', order: 1, visible: true }],
      snapshots: { default_interval_min: 0, min_interval_min: 15, on_request_min_gap_s: 60 },
      live: { cap_s: 300, rest_s: 60, opens_per_hour: 40, linger_s: 8 },
      detection: {
        frame_height: 180,
        sample_fps: 5,
        improve_contrast: true,
        background: { seed: 'reference_still', alpha: 0.01, calibration_alpha: 0.2 },
        lighting: { skip_fraction: 0.8, skip_frames_after: 5 },
        max_area_fraction: 0.9,
        min_event_frames: 2,
        merge_gap_s: 2,
        stills: { max: 4, method: 'iframe_ssim', target_width: 1280 },
      },
      zones: [],
      alert_rules: [],
      alert_targets: [],
      alerts: { max_age_s: 600, max_per_hour: 20 },
      retention: { alert_days: 30, detection_days: 10, share_cap_gb: 200 },
      card: { keep_days: 30, min_free_pct: 20, warn_free_gb: 4, cleanup_window: '03:00-04:00', archive_backup_folder: false },
      push_events: false,
    },
    esp_devices: {
      'display-1': {
        name: 'Hall display',
        summary_cameras: [],
        live: { fit: 'contain', fps_max: 15, quality: 60, auto_open_doorbell: false },
        screen: { sleep: '23:00-06:30', wake_on_motion: false },
        alerts: { banner: true, banner_s: 20, chime: true, chime_volume: 45, quiet: '22:00-07:00', cameras: [], ring_s: 30, hl_s: 30 },
      },
    },
    webapp: { public_url: '', roles: { admin: 'admin', viewer: 'viewer' }, users: {}, default_role: 'none', trusted_proxies: [] },
  } as unknown as ConfigBody['config'];
  patch(config);
  return { etag, version, config, rejection: null };
}

/** GET /alerts/state. */
export function alertsState(overrides: Partial<AlertsState> = {}): AlertsState {
  return {
    unread: 0,
    unread_events: 0,
    read_before: 0,
    snoozes: [],
    detector: { state: 'ready', reason: null, detector: 'fake' },
    targets: [],
    rate: { max_per_hour: 20, sent_last_hour: 0, limited: false },
    ...overrides,
  };
}

/** A rule as the hub returns it (every member present, defaults filled in). */
export function rule(id: string, overrides: Partial<AlertRuleCfg> = {}): AlertRuleCfg {
  return {
    id,
    name: id,
    enabled: true,
    cameras: [],
    labels: [],
    kinds: ['motion', 'doorbell'],
    required_zones: [],
    severity: 'alert',
    schedule: { windows: [] },
    armed: 'any',
    cooldown_s: { per_camera: 120, global: 0 },
    notify_on: ['new', 'severity_upgrade'],
    in_app: true,
    external: true,
    targets: [],
    attach: 'best_still',
    title: '{what} at {camera}',
    body: '{what} at {camera} at {time} on {date}',
    link: '{base_url}/events/{event_id}',
    snooze_until: null,
    ...overrides,
  };
}

export function alertRecord(overrides: Partial<AlertRecord> = {}): AlertRecord {
  return {
    id: 1,
    event: 'ev1',
    rule: 'people',
    camera: 'front',
    ts: 1795000000,
    created: 1795000030,
    fired: true,
    reason: null,
    label: 'person',
    title: 'Person at Front',
    still: null,
    deliveries: [],
    next_retry: null,
    ...overrides,
  };
}
