// Every hub call the app makes, in one place.

import { cachedRead } from '../lib/offline/reads';
import { ensureOwner } from '../lib/offline/store';
import { ApiError, request, urlFor, type QueryParams } from './client';
import type {
  AlertsPage,
  AlertsState,
  AuditPage,
  BlinkDescription,
  BlinkState,
  CamerasResponse,
  ConfigBody,
  ConfigDoc,
  ConfigVersion,
  DeviceOp,
  DevicesResponse,
  DeviceWithKey,
  EventPatch,
  EventsPage,
  ExportLog,
  ExportPlan,
  HealthResponse,
  HubEvent,
  JsonSchema,
  MarkAllResult,
  Me,
  SecretsList,
  Snooze,
  SweepReport,
  SystemInfo,
  TargetTestResult,
  TimelineResponse,
} from './types';

/**
 * The contract types these responses as "an object" only (hub gap), so their shape is asserted
 * here, in one place, rather than at every use.
 */
function untyped<T>(data: unknown): T {
  return data as T;
}

export type EventsQuery = NonNullable<QueryParams<'/api/v1/events', 'get'>>;
export type TimelineQuery = NonNullable<QueryParams<'/api/v1/timeline', 'get'>>;
export type ExportQuery = NonNullable<QueryParams<'/api/v1/export/plan', 'get'>>;
export type AuditQuery = NonNullable<QueryParams<'/api/v1/audit', 'get'>>;
export type StillQuery = NonNullable<QueryParams<'/api/v1/cameras/{camera_id}/still', 'get'>>;

export type SnapshotOutcome =
  | { kind: 'requested' }
  | { kind: 'cached'; retryAfterS: number }
  | { kind: 'unavailable'; blink: BlinkState | null; detail: string };

export type BlinkLoginStart =
  | { kind: 'started'; data: Record<string, unknown> }
  | { kind: 'unavailable'; reason: string; detail: string; blink: BlinkState | null };

/** Reads the family uses offline (lib/offline/reads.ts): asked of the hub first, kept, and shown from this device when it is out of reach. */
const RECENT_EVENT_PAGES = { prefix: 'events:', max: 10 };
const OPENED_EVENTS = { prefix: 'event:', max: 200 };

export const api = {
  async me(): Promise<Me> {
    return cachedRead('me', async () => (await request('get', '/api/v1/me')).data, { fresh: (me) => ensureOwner(me.user) });
  },

  // ---- cameras ------------------------------------------------------------------------------------

  async cameras(): Promise<CamerasResponse> {
    return cachedRead('cameras', async () => untyped<CamerasResponse>((await request('get', '/api/v1/cameras')).data));
  },

  cameraStillUrl(cameraId: string, query: StillQuery & { v?: string | null }): string {
    // `v` is not a hub parameter: it changes the address when the still changes, so the
    // browser fetches the new picture. The hub ignores unknown query parameters.
    const { v, ...rest } = query;
    const url = urlFor('/api/v1/cameras/{camera_id}/still', { path: { camera_id: cameraId }, query: rest });
    return v ? `${url}${url.includes('?') ? '&' : '?'}v=${encodeURIComponent(v)}` : url;
  },

  /** On-request snapshot: 202 requested, 200 cached, 503 while Blink is not available. */
  async refreshStill(cameraId: string): Promise<SnapshotOutcome> {
    try {
      const res = await request('post', '/api/v1/cameras/{camera_id}/still/refresh', { path: { camera_id: cameraId } });
      const body = (res.data ?? {}) as { status?: string; retry_after_s?: number };
      if (body.status === 'cached') return { kind: 'cached', retryAfterS: body.retry_after_s ?? 0 };
      return { kind: 'requested' };
    } catch (err) {
      if (err instanceof ApiError && err.status === 503) {
        return { kind: 'unavailable', blink: err.body?.blink ?? null, detail: err.detail };
      }
      throw err;
    }
  },

  // ---- events -------------------------------------------------------------------------------------

  async events(query: EventsQuery, signal?: AbortSignal): Promise<EventsPage> {
    const load = async () => untyped<EventsPage>((await request('get', '/api/v1/events', { query, signal })).data);
    // A first page (no cursor) is kept per filter: the recent list opens offline as it was last seen.
    return query.cursor ? load() : cachedRead(`events:${JSON.stringify(query)}`, load, { group: RECENT_EVENT_PAGES });
  },

  /** Camera events overlapping a range, compact (the Timeline page). Typed by the contract. */
  async timeline(query: TimelineQuery, signal?: AbortSignal): Promise<TimelineResponse> {
    const load = async () => (await request('get', '/api/v1/timeline', { query, signal })).data;
    // The page's main read (a range) is kept as "the last viewed range"; stepping reads (order, limit, camera) are not.
    return query.order || query.limit || query.camera ? load() : cachedRead('timeline', load);
  },

  /** What an export would hold (admin). With meta, the text of export.csv and index.html too. */
  async exportPlan(query: ExportQuery, signal?: AbortSignal): Promise<ExportPlan> {
    return (await request('get', '/api/v1/export/plan', { query, signal })).data;
  },

  /** The streamed ZIP of an export, for a download link. */
  exportZipUrl(query: Omit<ExportQuery, 'meta'>): string {
    return urlFor('/api/v1/export.zip', { query });
  },

  /** Tell the hub's log about a folder export the browser wrote. */
  async exportLog(body: ExportLog): Promise<void> {
    await request('post', '/api/v1/export/log', { body });
  },

  async event(id: string, signal?: AbortSignal): Promise<HubEvent> {
    const load = async () => untyped<HubEvent>((await request('get', '/api/v1/events/{event_id}', { path: { event_id: id }, signal })).data);
    return cachedRead(`event:${id}`, load, { group: OPENED_EVENTS });
  },

  async patchEvent(id: string, patch: EventPatch): Promise<HubEvent> {
    return untyped<HubEvent>((await request('patch', '/api/v1/events/{event_id}', { path: { event_id: id }, body: patch })).data);
  },

  async deleteEvent(id: string): Promise<void> {
    await request('delete', '/api/v1/events/{event_id}', { path: { event_id: id } });
  },

  clipUrl(eventId: string, download = false): string {
    return urlFor('/api/v1/events/{event_id}/clip', { path: { event_id: eventId }, query: download ? { download: true } : {} });
  },

  thumbUrl(eventId: string): string {
    return urlFor('/api/v1/events/{event_id}/thumb', { path: { event_id: eventId } });
  },

  stillUrl(stillId: string, query: NonNullable<QueryParams<'/api/v1/stills/{still_id}', 'get'>> = {}): string {
    return urlFor('/api/v1/stills/{still_id}', { path: { still_id: stillId }, query });
  },

  async markAllReviewed(before?: number): Promise<MarkAllResult> {
    const res = await request('post', '/api/v1/events/mark-all-reviewed', { body: before === undefined ? null : { before } });
    return untyped<MarkAllResult>(res.data);
  },

  // ---- alerts -------------------------------------------------------------------------------------

  async alertsState(signal?: AbortSignal): Promise<AlertsState> {
    return untyped<AlertsState>((await request('get', '/api/v1/alerts/state', { signal })).data);
  },

  async alerts(query: { limit?: number; before?: number; camera?: string; fired?: boolean; event?: string } = {}): Promise<AlertsPage> {
    return untyped<AlertsPage>((await request('get', '/api/v1/alerts', { query })).data);
  },

  /** Hold alerts back: scope `all`, `camera:<id>` or `rule:<id>`. */
  async snooze(scope: string, minutes: number): Promise<Snooze[]> {
    const res = await request('post', '/api/v1/alerts/snooze', { body: { scope, minutes } });
    return untyped<{ snoozes: Snooze[] }>(res.data).snoozes;
  },

  async unsnooze(scope: string): Promise<void> {
    await request('delete', '/api/v1/alerts/snooze/{scope}', { path: { scope } });
  },

  /** Send a sample alert. 200 {ok, error}; 404 no_target and 409 secret_missing throw. */
  async testTarget(name: string): Promise<TargetTestResult> {
    return untyped<TargetTestResult>((await request('post', '/api/v1/alerts/targets/{name}/test', { path: { name } })).data);
  },

  // ---- system and displays ------------------------------------------------------------------------

  /** The audit log, newest first (admin only). */
  async audit(query: AuditQuery = {}): Promise<AuditPage> {
    return (await request('get', '/api/v1/audit', { query })).data;
  },

  async system(): Promise<SystemInfo> {
    return untyped<SystemInfo>((await request('get', '/api/v1/system')).data);
  },

  /** The health watch: every check with its level (every role). Typed by the contract. */
  async health(signal?: AbortSignal): Promise<HealthResponse> {
    return (await request('get', '/api/v1/health', { signal })).data;
  },

  async sweep(): Promise<SweepReport> {
    return untyped<SweepReport>((await request('post', '/api/v1/retention/sweep')).data);
  },

  async devices(): Promise<DevicesResponse> {
    return untyped<DevicesResponse>((await request('get', '/api/v1/devices')).data);
  },

  async addDevice(id: string, name: string | null): Promise<DeviceWithKey> {
    return untyped<DeviceWithKey>((await request('post', '/api/v1/devices', { body: { id, name } })).data);
  },

  async rotateKey(id: string): Promise<DeviceWithKey> {
    return untyped<DeviceWithKey>((await request('post', '/api/v1/devices/{device_id}/key', { path: { device_id: id } })).data);
  },

  async deleteDevice(id: string): Promise<void> {
    await request('delete', '/api/v1/devices/{device_id}', { path: { device_id: id } });
  },

  async sendCommand(id: string, op: DeviceOp): Promise<{ id: number; op: DeviceOp }> {
    const res = await request('post', '/api/v1/devices/{device_id}/cmd', { path: { device_id: id }, body: { op } });
    return untyped<{ id: number; op: DeviceOp }>(res.data);
  },

  // ---- configuration ------------------------------------------------------------------------------

  async configSchema(): Promise<JsonSchema> {
    return untyped<JsonSchema>((await request('get', '/api/v1/config/schema')).data);
  },

  async config(): Promise<ConfigBody> {
    return untyped<ConfigBody>((await request('get', '/api/v1/config')).data);
  },

  /** JSON merge patch with If-Match. Throws ApiError 412 (someone else saved) or 422 (invalid). */
  async patchConfig(patch: Partial<ConfigDoc> | Record<string, unknown>, etag: string): Promise<ConfigBody> {
    const res = await request('patch', '/api/v1/config', { body: patch, headers: { 'If-Match': `"${etag}"` } });
    return untyped<ConfigBody>(res.data);
  },

  async configHistory(): Promise<ConfigVersion[]> {
    return untyped<{ versions: ConfigVersion[] }>((await request('get', '/api/v1/config/history')).data).versions;
  },

  async configVersion(version: number): Promise<{ version: number; config: ConfigDoc }> {
    const res = await request('get', '/api/v1/config/history/{version}', { path: { version } });
    return untyped<{ version: number; config: ConfigDoc }>(res.data);
  },

  async rollback(version: number): Promise<ConfigBody> {
    return untyped<ConfigBody>((await request('post', '/api/v1/config/rollback/{version}', { path: { version } })).data);
  },

  async secrets(): Promise<SecretsList> {
    return untyped<SecretsList>((await request('get', '/api/v1/secrets')).data);
  },

  async setSecret(name: string, value: string): Promise<void> {
    await request('put', '/api/v1/secrets/{name}', { path: { name }, body: { value } });
  },

  async deleteSecret(name: string): Promise<void> {
    await request('delete', '/api/v1/secrets/{name}', { path: { name } });
  },

  // ---- Blink --------------------------------------------------------------------------------------

  async blink(): Promise<BlinkDescription> {
    return untyped<BlinkDescription>((await request('get', '/api/v1/blink')).data);
  },

  /** Begin the hosted-page sign-in. The hub talks to Blink; this page never does. */
  async blinkLoginStart(): Promise<BlinkLoginStart> {
    try {
      const res = await request('post', '/api/v1/blink/login/start');
      return { kind: 'started', data: (res.data ?? {}) as Record<string, unknown> };
    } catch (err) {
      if (err instanceof ApiError && err.status === 503) {
        return { kind: 'unavailable', reason: err.code, detail: err.detail, blink: err.body?.blink ?? null };
      }
      throw err;
    }
  },

  /** Ask Blink to send the PIN it wants after a sign-in. */
  async blinkPinSend(): Promise<BlinkDescription> {
    return untyped<BlinkDescription>((await request('post', '/api/v1/blink/pin/send')).data);
  },

  async blinkPin(pin: string): Promise<BlinkDescription> {
    return untyped<BlinkDescription>((await request('post', '/api/v1/blink/pin', { body: { pin } })).data);
  },

  async blinkLogout(): Promise<BlinkDescription> {
    return untyped<BlinkDescription>((await request('post', '/api/v1/blink/logout')).data);
  },

  /** Read Blink's camera list and status now (202; the page updates when the read is done). */
  async blinkRefresh(): Promise<void> {
    await request('post', '/api/v1/blink/refresh');
  },

  async blinkLoginComplete(callbackUrl: string): Promise<
    { kind: 'done'; blink: BlinkDescription } | { kind: 'unavailable'; reason: string; detail: string }
  > {
    try {
      const res = await request('post', '/api/v1/blink/login/complete', { body: { callback_url: callbackUrl } });
      return { kind: 'done', blink: untyped<BlinkDescription>(res.data) };
    } catch (err) {
      if (err instanceof ApiError && err.status === 503) {
        return { kind: 'unavailable', reason: err.code, detail: err.detail };
      }
      throw err;
    }
  },
};

/** Plain words for an error, for the person using the page. */
export function describeError(err: unknown): string {
  if (!(err instanceof ApiError)) return err instanceof Error ? err.message : 'Something went wrong.';
  switch (err.code) {
    case 'network':
      return 'The hub cannot be reached. Check the connection and try again.';
    case 'admin_required':
      return 'This needs the admin role.';
    case 'family_required':
      return 'This needs the family or admin role.';
    case 'export_not_allowed':
      return 'Exporting needs the family or admin role.';
    case 'bad_origin':
      return 'The hub refused a change that did not come from this app. Reload the page and try again.';
    case 'signin_required':
      return 'Your sign-in has run out. Reload the page to sign in again.';
    case 'untrusted_peer':
    case 'no_identity':
      return 'You are not signed in through the proxy. Reload the page to sign in again.';
    case 'no_role':
      return 'Your account has no role on this hub. Ask the admin to give you one.';
    case 'etag_mismatch':
      return 'Someone else saved a change first.';
    case 'invalid_config':
      return 'The hub refused the change because some values are not valid.';
    case 'device_offline':
      return 'The display is not connected, so it cannot take commands now.';
    case 'device_exists':
      return 'A display with this id already exists.';
    case 'no_device':
      return 'That display no longer exists.';
    case 'no_event':
      return 'That event no longer exists.';
    case 'no_clip':
    case 'clip_gone':
      return 'The clip for this event is no longer on the share.';
    case 'no_version':
      return 'That saved version is no longer kept.';
    case 'no_secret':
      return 'That secret no longer exists.';
    case 'no_target':
      return 'That alert target no longer exists.';
    case 'secret_missing':
      return 'The address for this target is not stored yet. Store it first.';
    case 'no_snooze':
      return 'That snooze had already ended.';
    case 'bad_snooze':
      return 'The hub refused that snooze time.';
    case 'blink_not_configured':
      return 'Blink is not set up on this hub yet.';
    default:
      if (err.status >= 500) return `The hub had a problem (${err.status}). Try again in a moment.`;
      return err.detail || `The request failed (${err.status}).`;
  }
}
