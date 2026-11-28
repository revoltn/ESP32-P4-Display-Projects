import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { AlertRuleCfg, AlertTargetCfg, AlertsState, ConfigBody } from '../api/types';
import { applyMergePatch } from '../lib/mergePatch';
import { alertsState, camera, configBody, me, rule } from './fixtures';
import { FakeHub, renderApp, type Call } from './harness';

interface Box {
  body: ConfigBody;
  version: number;
  state: AlertsState;
  /** Called before a PATCH is applied: lets a test play "someone else saved first". */
  before?: (call: Call, box: Box) => unknown;
}

function setup(rules: AlertRuleCfg[] = [], targets: AlertTargetCfg[] = [], state: Partial<AlertsState> = {}) {
  const box: Box = {
    version: 1,
    body: configBody('e1', 1, (doc) => {
      doc.system.alert_rules = rules;
      doc.system.alert_targets = targets;
    }),
    state: alertsState({ targets: targets.map((t) => ({ name: t.name, enabled: t.enabled, secret_set: true })), ...state }),
  };
  const hub = new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front door'), camera('back', 'Back yard')], blink: 'ok' })
    .on('GET /api/v1/alerts/state', () => box.state)
    .on('GET /api/v1/config', () => box.body)
    .on('PATCH /api/v1/config', (call) => {
      const early = box.before?.(call, box);
      if (early) return early;
      const ifMatch = String(call.headers['If-Match'] ?? '').replace(/"/g, '');
      if (ifMatch !== box.body.etag) return { status: 412, body: { error: 'etag_mismatch', detail: 'someone else saved' } };
      box.version += 1;
      box.body = { ...box.body, etag: `e${box.version}`, version: box.version, config: applyMergePatch(box.body.config, call.body) as ConfigBody['config'] };
      return box.body;
    })
    .on('PUT /api/v1/secrets/alert_phone', { status: 204 })
    .on('DELETE /api/v1/secrets/alert_phone', { status: 204 });
  return { hub, box };
}

const patches = (hub: FakeHub) => hub.callsTo('PATCH', '/api/v1/config');
const lastPatch = (hub: FakeHub) => patches(hub).at(-1)!.body as { system: Record<string, unknown> };

function fill(label: string, value: string) {
  fireEvent.change(screen.getByLabelText(label), { target: { value } });
}

async function open(hub: FakeHub, role: 'admin' | 'viewer' = 'admin') {
  const r = renderApp('/settings/alerts', hub, me(role));
  if (role === 'admin') await screen.findByRole('heading', { name: 'Targets' });
  return r;
}

afterEach(() => vi.restoreAllMocks());

describe('who may open it', () => {
  it('is for admins; a viewer gets the plain notice and no request for the configuration', async () => {
    const { hub } = setup();
    renderApp('/settings/alerts', hub, me('viewer'));
    expect(await screen.findByText(/Settings are for admins/)).toBeInTheDocument();
    expect(hub.callsTo('GET', '/api/v1/config')).toHaveLength(0);
  });

  it('has its own tab in Settings', async () => {
    const { hub } = setup();
    await open(hub);
    expect(within(screen.getByRole('navigation', { name: 'Settings' })).getByRole('link', { name: 'Alerts' })).toHaveClass('active');
  });

  it('keeps /zones as the "later" page and says where alert rules are', async () => {
    const { hub } = setup();
    renderApp('/zones', hub, me('admin'));
    expect(await screen.findByRole('heading', { name: 'Zones' })).toBeInTheDocument();
    expect(screen.getByText(/Alert rules and targets are under Settings, Alerts/)).toBeInTheDocument();
  });
});

describe('adding a target', () => {
  it('builds the address in the browser, stores it as a secret, then adds the target to the configuration', async () => {
    const { hub, box } = setup();
    await open(hub);
    expect(screen.getByText(/No targets yet/)).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Add a target' }));
    fill('Name', 'phone');
    fill('Bot token', '123456:AAAbbbCCC-secret');
    fill('Chat id', '777');
    fireEvent.click(screen.getByRole('button', { name: 'Add target' }));
    await screen.findByText(/Target “phone” added/);

    const put = hub.callsTo('PUT', '/api/v1/secrets/alert_phone');
    expect(put).toHaveLength(1);
    expect(put[0]!.body).toEqual({ value: 'tgram://123456:AAAbbbCCC-secret/777' });
    expect(patches(hub)).toHaveLength(1);
    expect(patches(hub)[0]!.headers['If-Match']).toBe('"e1"');
    expect(lastPatch(hub)).toEqual({ system: { alert_targets: [{ name: 'phone', secret: 'alert_phone', enabled: true }] } });
    // The secret goes to the secret store only: not into the configuration, not back onto the page.
    expect(JSON.stringify(patches(hub).map((p) => p.body))).not.toContain('AAAbbbCCC');
    expect(JSON.stringify(box.body)).not.toContain('AAAbbbCCC');
    expect(document.body.innerHTML).not.toContain('AAAbbbCCC');
    expect(screen.queryByRole('form', { name: 'Add a target' })).toBeNull();
    // The order matters: no target without its address.
    expect(hub.calls.findIndex((c) => c.method === 'PUT')).toBeLessThan(hub.calls.findIndex((c) => c.method === 'PATCH'));
  });

  it('uses password fields for everything secret', async () => {
    const { hub } = setup();
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a target' }));
    expect(screen.getByLabelText('Bot token')).toHaveAttribute('type', 'password');
    fireEvent.change(screen.getByLabelText('Service'), { target: { value: 'discord' } });
    expect(screen.getByLabelText('Webhook address')).toHaveAttribute('type', 'password');
  });

  const cases: { name: string; service: string; fields: Record<string, string>; url: string }[] = [
    { name: 'Slack', service: 'slack', fields: { 'Bot token': 'xoxb-111-abc', Channel: '#alerts' }, url: 'slack://xoxb-111-abc/%23alerts' },
    { name: 'Discord', service: 'discord', fields: { 'Webhook address': 'https://discord.com/api/webhooks/42/tok-en' }, url: 'discord://42/tok-en' },
    { name: 'ntfy', service: 'ntfy', fields: { Topic: 'hub-secret-topic' }, url: 'ntfys://hub-secret-topic' },
    {
      name: 'e-mail',
      service: 'email',
      fields: { 'SMTP server': 'smtp.example.org', 'User name': 'me', Password: 'pw', 'Send to': 'you@example.org' },
      url: 'mailtos://me:pw@smtp.example.org:587/you%40example.org?mode=starttls',
    },
    { name: 'a raw Apprise address', service: 'raw', fields: { 'Apprise address': 'json://example.test/hook' }, url: 'json://example.test/hook' },
  ];
  it.each(cases)('builds the $name address', async ({ service, fields, url }) => {
    const { hub } = setup();
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a target' }));
    fill('Name', 'phone');
    fireEvent.change(screen.getByLabelText('Service'), { target: { value: service } });
    for (const [label, value] of Object.entries(fields)) fill(label, value);
    fireEvent.click(screen.getByRole('button', { name: 'Add target' }));
    await screen.findByText(/Target “phone” added/);
    expect(hub.callsTo('PUT', '/api/v1/secrets/alert_phone')[0]!.body).toEqual({ value: url });
  });

  it('says what is wrong and sends nothing', async () => {
    const { hub } = setup([], [{ name: 'phone', secret: 'alert_phone', enabled: true }]);
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a target' }));
    fill('Name', 'phone');
    fill('Bot token', 'nonsense');
    fill('Chat id', '1');
    fireEvent.click(screen.getByRole('button', { name: 'Add target' }));
    expect(await screen.findByText('A target with this name exists.')).toBeInTheDocument();
    expect(screen.getByText(/A Telegram bot token looks like/)).toBeInTheDocument();
    expect(hub.callsTo('PUT', '/api/v1/secrets/alert_phone')).toHaveLength(0);
    expect(patches(hub)).toHaveLength(0);
  });

  it('shows the hub’s refusal and does not echo the address', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', { status: 422, body: { error: 'invalid_config', detail: 'bad', errors: [{ loc: 'body.system.alert_targets.0.name', msg: 'string too short' }] } });
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a target' }));
    fill('Name', 'phone');
    fill('Bot token', '1:abc');
    fill('Chat id', '1');
    fireEvent.click(screen.getByRole('button', { name: 'Add target' }));
    expect(await screen.findByText('system.alert_targets.0.name: string too short')).toBeInTheDocument();
    expect(document.body.innerHTML).not.toContain('tgram://');
  });
});

describe('the targets list', () => {
  const phone = { name: 'phone', secret: 'alert_phone', enabled: true };

  it('shows whether the address is stored, never the address', async () => {
    const { hub } = setup([], [phone, { name: 'chat', secret: 'alert_chat', enabled: false }], {
      targets: [
        { name: 'phone', enabled: true, secret_set: true },
        { name: 'chat', enabled: false, secret_set: false },
      ],
    });
    await open(hub);
    const rows = screen.getAllByTestId('target');
    expect(within(rows[0]!).getByText('address stored')).toBeInTheDocument();
    expect(within(rows[1]!).getByText('address missing')).toBeInTheDocument();
    expect(within(rows[1]!).getByText('off')).toBeInTheDocument();
    expect(within(rows[1]!).getByRole('button', { name: 'Send test' })).toBeDisabled(); // nothing to send with
    expect(hub.callsTo('GET', '/api/v1/secrets')).toHaveLength(0);
  });

  it('"Send test" shows whether it worked, with the hub’s error text', async () => {
    const { hub } = setup([], [phone]);
    hub.on('POST /api/v1/alerts/targets/phone/test', { ok: true, error: null });
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Send test' }));
    expect(await screen.findByTestId('test-result')).toHaveTextContent('Sent. Look for it on the service.');
    hub.on('POST /api/v1/alerts/targets/phone/test', { ok: false, error: 'Connection refused (telegram)' });
    fireEvent.click(screen.getByRole('button', { name: 'Send test' }));
    await waitFor(() => expect(screen.getByTestId('test-result')).toHaveTextContent('Failed: Connection refused (telegram)'));
    expect(screen.getByTestId('test-result')).toHaveClass('bad');
    hub.on('POST /api/v1/alerts/targets/phone/test', { status: 409, body: { error: 'secret_missing', detail: 'store the secret first' } });
    fireEvent.click(screen.getByRole('button', { name: 'Send test' }));
    await waitFor(() => expect(screen.getByTestId('test-result')).toHaveTextContent('address for this target is not stored'));
  });

  it('"Replace address" stores a new address and changes nothing else', async () => {
    const { hub } = setup([], [phone]);
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Replace address' }));
    expect(screen.queryByLabelText('Name')).toBeNull(); // the name is fixed
    fill('Bot token', '9:newtoken');
    fill('Chat id', '5');
    fireEvent.click(within(screen.getByRole('form', { name: /Replace the address of phone/ })).getByRole('button', { name: 'Replace address' }));
    await screen.findByText(/The address of “phone” was replaced/);
    expect(hub.callsTo('PUT', '/api/v1/secrets/alert_phone')[0]!.body).toEqual({ value: 'tgram://9:newtoken/5' });
    expect(patches(hub)).toHaveLength(0);
  });

  it('can be turned off and on', async () => {
    const { hub, box } = setup([], [phone]);
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Turn off' }));
    await waitFor(() => expect(box.body.config.system.alert_targets[0]!.enabled).toBe(false));
    expect(await screen.findByRole('button', { name: 'Turn on' })).toBeInTheDocument();
  });

  it('removing one takes it out of the rules that name it, and deletes its address', async () => {
    const { hub, box } = setup([rule('people', { targets: ['phone', 'chat'] }), rule('other', { targets: [] })], [phone, { name: 'chat', secret: 'alert_chat', enabled: true }]);
    await open(hub);
    fireEvent.click(within(screen.getAllByTestId('target')[0]!).getByRole('button', { name: 'Remove' }));
    const dialog = await screen.findByRole('dialog');
    expect(dialog).toHaveTextContent('people');
    fireEvent.click(within(dialog).getByRole('button', { name: 'Remove' }));
    await screen.findByText('Target “phone” removed.');
    const sent = lastPatch(hub).system as { alert_targets: { name: string }[]; alert_rules: { id: string; targets: string[] }[] };
    expect(sent.alert_targets.map((t) => t.name)).toEqual(['chat']);
    expect(sent.alert_rules.find((r) => r.id === 'people')!.targets).toEqual(['chat']);
    expect(box.body.config.system.alert_targets).toHaveLength(1);
    expect(hub.callsTo('DELETE', '/api/v1/secrets/alert_phone')).toHaveLength(1);
  });
});

describe('rules', () => {
  it('has a ready-made "Person at any camera" with the 120 s and 45 s cooldowns', async () => {
    const { hub, box } = setup();
    await open(hub);
    expect(screen.getByText('No rules yet.')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: /Use “Person at any camera”/ }));
    expect(screen.getByLabelText('Name')).toHaveValue('Person at any camera');
    expect(screen.getByLabelText('Cooldown for the same camera (seconds)')).toHaveValue('120');
    expect(screen.getByLabelText('Cooldown across all cameras (seconds)')).toHaveValue('45');
    expect(screen.getByRole('button', { name: 'Person', pressed: true })).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('save-rule'));
    await screen.findByText(/Rule “Person at any camera” added/);
    expect(lastPatch(hub).system.alert_rules).toEqual([
      expect.objectContaining({ id: 'person-anywhere', name: 'Person at any camera', labels: ['person'], cameras: [], cooldown_s: { per_camera: 120, global: 45 }, in_app: true, external: true, title: '{what} at {camera}' }),
    ]);
    expect(box.body.config.system.alert_rules).toHaveLength(1);
    expect(screen.getByTestId('rule')).toHaveTextContent('person at any camera');
    // Once it exists the shortcut is gone.
    expect(screen.queryByRole('button', { name: /Use “Person at any camera”/ })).toBeNull();
  });

  it('adds a rule of my own: cameras, labels, a time window, targets', async () => {
    const { hub } = setup([], [{ name: 'phone', secret: 'alert_phone', enabled: true }]);
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a rule' }));
    fill('Name', 'Night vehicles');
    fireEvent.click(screen.getByRole('button', { name: 'Front door' }));
    fireEvent.click(screen.getByRole('button', { name: 'Vehicle' }));
    fireEvent.click(screen.getByRole('button', { name: 'Add a time window' }));
    expect(screen.getByTestId('window')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Sat' })); // off
    fireEvent.click(screen.getByRole('button', { name: 'phone' }));
    fill('Cooldown for the same camera (seconds)', '300');
    fill('Title', '{what} at {camera} ({rule})');
    fireEvent.click(screen.getByTestId('save-rule'));
    await screen.findByText(/Rule “Night vehicles” added/);
    expect(lastPatch(hub).system.alert_rules).toEqual([
      expect.objectContaining({
        id: 'night-vehicles',
        cameras: ['front'],
        labels: ['vehicle'],
        targets: ['phone'],
        schedule: { windows: [{ days: ['mon', 'tue', 'wed', 'thu', 'fri', 'sun'], start: '22:00', end: '06:00' }] },
        cooldown_s: { per_camera: 300, global: 0 },
        title: '{what} at {camera} ({rule})',
      }),
    ]);
  });

  it('lists the names a title may use, and a button adds one', async () => {
    const { hub } = setup();
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a rule' }));
    for (const n of ['what', 'label', 'camera', 'camera_id', 'zones', 'time', 'date', 'event_id', 'base_url', 'rule']) {
      expect(screen.getByRole('button', { name: `{${n}}` })).toBeInTheDocument();
    }
    fireEvent.click(screen.getByRole('button', { name: '{time}' }));
    expect(screen.getByLabelText('Title')).toHaveValue('{what} at {camera}{time}');
  });

  it('checks the title against the allowed names before sending, and says which name is wrong', async () => {
    const { hub } = setup();
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a rule' }));
    fill('Name', 'Bad title');
    fill('Title', '{what} at {place}');
    fireEvent.click(screen.getByTestId('save-rule'));
    expect(await screen.findByText(/Unknown name: \{place\}/)).toBeInTheDocument();
    expect(patches(hub)).toHaveLength(0);
    expect(screen.getByLabelText('Title')).toHaveAttribute('aria-invalid', 'true');
  });

  it('shows the hub’s own error when it refuses a rule', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', {
      status: 422,
      body: { error: 'invalid_config', detail: 'invalid', errors: [{ loc: 'body.system.alert_rules.0.title', msg: 'Value error, unknown name {zzz}' }] },
    });
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a rule' }));
    fill('Name', 'Anything');
    fireEvent.click(screen.getByTestId('save-rule'));
    expect(await screen.findByText('system.alert_rules.0.title: Value error, unknown name {zzz}')).toBeInTheDocument();
    expect(screen.getByTestId('rule-editor')).toBeInTheDocument(); // still there to fix
  });

  it('refuses a rule that tells nobody, and a bad cooldown, before sending', async () => {
    const { hub } = setup();
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a rule' }));
    fill('Name', 'x');
    fireEvent.click(screen.getByRole('checkbox', { name: 'The app and the displays' }));
    fireEvent.click(screen.getByRole('checkbox', { name: 'Targets' }));
    fill('Cooldown for the same camera (seconds)', 'soon');
    fireEvent.click(screen.getByTestId('save-rule'));
    expect(await screen.findByText(/Turn on at least one of/)).toBeInTheDocument();
    expect(screen.getByText('A whole number of seconds, 0 or more.')).toBeInTheDocument();
    expect(patches(hub)).toHaveLength(0);
  });

  it('editing keeps what the editor does not show', async () => {
    const stored = rule('people', { name: 'People', labels: ['person'], required_zones: ['porch'], armed: 'armed' });
    const { hub, box } = setup([stored, rule('other')]);
    box.body.config.system.zones = [{ id: 'porch', camera_id: 'front', name: 'Porch', enabled: true, kind: 'include', polygon: [[0, 0], [1, 0], [1, 1]], color: '#ff9900', sensitivity: {} } as never];
    await open(hub);
    fireEvent.click(within(screen.getAllByTestId('rule')[0]!).getByRole('button', { name: 'Edit' }));
    fill('Name', 'People at night');
    fireEvent.click(screen.getByTestId('save-rule'));
    await screen.findByText(/Rule “People at night” saved/);
    const sent = lastPatch(hub).system.alert_rules as AlertRuleCfg[];
    expect(sent.map((r) => r.id)).toEqual(['people', 'other']);
    expect(sent[0]).toMatchObject({ name: 'People at night', required_zones: ['porch'], armed: 'armed', labels: ['person'] });
  });

  it('can be turned off and removed', async () => {
    const { hub, box } = setup([rule('a', { name: 'A' }), rule('b', { name: 'B' })]);
    await open(hub);
    fireEvent.click(within(screen.getAllByTestId('rule')[0]!).getByRole('button', { name: 'Turn off' }));
    await waitFor(() => expect(box.body.config.system.alert_rules[0]!.enabled).toBe(false));
    fireEvent.click(within(screen.getAllByTestId('rule')[1]!).getByRole('button', { name: 'Remove' }));
    fireEvent.click(within(await screen.findByRole('dialog')).getByRole('button', { name: 'Remove' }));
    await screen.findByText('Rule “B” removed.');
    expect(box.body.config.system.alert_rules.map((r) => r.id)).toEqual(['a']);
  });

  it('survives someone else saving first: it reads their version and applies the change on top', async () => {
    const { hub, box } = setup([rule('a', { name: 'A' })]);
    let once = true;
    box.before = (_call, b) => {
      if (!once) return undefined;
      once = false;
      // Another admin adds a rule between my load and my save.
      b.version += 1;
      b.body = { ...b.body, etag: `e${b.version}`, version: b.version, config: applyMergePatch(b.body.config, { system: { alert_rules: [...b.body.config.system.alert_rules, rule('theirs', { name: 'Theirs' })] } }) as ConfigBody['config'] };
      return { status: 412, body: { error: 'etag_mismatch', detail: 'someone else saved' } };
    };
    await open(hub);
    fireEvent.click(screen.getByRole('button', { name: 'Add a rule' }));
    fill('Name', 'Mine');
    fireEvent.click(screen.getByTestId('save-rule'));
    await screen.findByText(/Rule “Mine” added/);
    expect(patches(hub)).toHaveLength(2);
    expect(patches(hub)[1]!.headers['If-Match']).toBe('"e2"');
    expect(box.body.config.system.alert_rules.map((r) => r.id)).toEqual(['a', 'theirs', 'mine']);
  });
});

describe('snooze', () => {
  it('holds back one camera for an hour, and ends it', async () => {
    const { hub, box } = setup();
    hub.on('POST /api/v1/alerts/snooze', (call) => {
      const b = call.body as { scope: string; minutes: number };
      box.state = { ...box.state, snoozes: [{ scope: b.scope, until: Math.floor(Date.now() / 1000) + b.minutes * 60, by: 'alex', at: 0 }] };
      return { snoozes: box.state.snoozes };
    });
    hub.on('DELETE /api/v1/alerts/snooze/camera%3Afront', { status: 204 });
    await open(hub);
    await waitFor(() => expect(within(screen.getByLabelText('Hold back')).getAllByRole('option')).toHaveLength(3));
    fireEvent.change(screen.getByLabelText('Hold back'), { target: { value: 'camera:front' } });
    expect(screen.getByRole('button', { name: 'Clear' })).toBeDisabled();
    fireEvent.click(screen.getByRole('button', { name: '1 hour' }));
    expect(await screen.findByText(/Camera Front door held back for 1 hour/)).toBeInTheDocument();
    expect(hub.callsTo('POST', '/api/v1/alerts/snooze')[0]!.body).toEqual({ scope: 'camera:front', minutes: 60 });
    await waitFor(() => expect(screen.getByTestId('snoozes')).toHaveTextContent('Camera Front door'));
    box.state = { ...box.state, snoozes: [] };
    fireEvent.click(screen.getByRole('button', { name: 'End now' }));
    await waitFor(() => expect(hub.callsTo('DELETE', '/api/v1/alerts/snooze/camera%3Afront')).toHaveLength(1));
    await waitFor(() => expect(screen.queryByTestId('snoozes')).toBeNull());
  });

  it('offers all alerts, each camera and each rule, in 30 minutes, 1 hour and 4 hours', async () => {
    const { hub } = setup([rule('people', { name: 'People' })]);
    hub.on('POST /api/v1/alerts/snooze', { snoozes: [] });
    await open(hub);
    await waitFor(() => expect(within(screen.getByLabelText('Hold back')).getAllByRole('option')).toHaveLength(4));
    const options = within(screen.getByLabelText('Hold back')).getAllByRole('option').map((o) => o.textContent);
    expect(options).toEqual(['All alerts', 'Camera: Front door', 'Camera: Back yard', 'Rule: People']);
    fireEvent.change(screen.getByLabelText('Hold back'), { target: { value: 'rule:people' } });
    fireEvent.click(screen.getByRole('button', { name: '4 hours' }));
    await waitFor(() => expect(hub.callsTo('POST', '/api/v1/alerts/snooze')).toHaveLength(1));
    expect(hub.callsTo('POST', '/api/v1/alerts/snooze')[0]!.body).toEqual({ scope: 'rule:people', minutes: 240 });
    fireEvent.change(screen.getByLabelText('Hold back'), { target: { value: 'all' } });
    fireEvent.click(screen.getByRole('button', { name: '30 minutes' }));
    await waitFor(() => expect(hub.callsTo('POST', '/api/v1/alerts/snooze')).toHaveLength(2));
    expect(hub.callsTo('POST', '/api/v1/alerts/snooze')[1]!.body).toEqual({ scope: 'all', minutes: 30 });
  });
});

describe('status', () => {
  it('shows the detector, the rate, and a clear warning when a rule needs a detector that is not there', async () => {
    const { hub } = setup([rule('people', { name: 'People', labels: ['person'] }), rule('any', { name: 'Anything' })], [], {
      detector: { state: 'unavailable', reason: 'no_model' },
      rate: { max_per_hour: 20, sent_last_hour: 20, limited: true },
    });
    await open(hub);
    expect(screen.getByTestId('detector-line')).toHaveTextContent('The detector is not available: its model file is not installed on the hub.');
    const warning = screen.getByText('These rules cannot fire until the detector works').closest('.notice')!;
    expect(warning).toHaveTextContent('People');
    expect(warning).not.toHaveTextContent('Anything');
    expect(screen.getByTestId('rate-line')).toHaveTextContent('last hour: 20 of 20');
    expect(screen.getByText(/limit reached/)).toBeInTheDocument();
  });

  it('shows no warning when the detector works, or when no rule needs it', async () => {
    const { hub } = setup([rule('people', { labels: ['person'] })], [], { detector: { state: 'ready', reason: null } });
    await open(hub);
    expect(screen.getByTestId('detector-line')).toHaveTextContent('The detector is working.');
    expect(screen.queryByText('These rules cannot fire until the detector works')).toBeNull();
  });

  it('shows no warning for any-movement rules while the detector is down', async () => {
    const { hub } = setup([rule('any')], [], { detector: { state: 'unavailable', reason: 'no_opencv' } });
    await open(hub);
    expect(screen.getByTestId('detector-line')).toHaveTextContent('its software is not installed');
    expect(screen.queryByText('These rules cannot fire until the detector works')).toBeNull();
  });

  it('still works when the hub has no alert state', async () => {
    const { hub } = setup();
    hub.on('GET /api/v1/alerts/state', { status: 404, body: { error: 'not_found' } });
    await open(hub);
    expect(screen.getByText(/did not report its alert state/)).toBeInTheDocument();
    expect(screen.getByRole('button', { name: 'Add a rule' })).toBeInTheDocument();
  });
});
