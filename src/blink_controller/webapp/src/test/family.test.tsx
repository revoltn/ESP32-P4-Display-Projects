// The family role, People settings and the Activity log (kents_plan_v02 2.1, 2.2). The hub enforces every rule
// (hub/tests/test_access.py); these tests check that each role sees what it may do and nothing it may not.

import { fireEvent, screen, waitFor, within } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import type { AuditPage, ConfigBody, PersonCfg } from '../api/types';
import { actionText, detailText } from '../components/ActivityLog';
import { canExport } from '../lib/export';
import { applyMergePatch } from '../lib/mergePatch';
import { atLeast, can, NEEDS, ROLES } from '../lib/roles';
import { idFromName, personProblem, splitLogins } from '../pages/settings/People';
import { alertsState, camera, configBody, event, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const system = {
  hub: { version: '0.1.0', started_at: '2026-11-20T00:00:00Z', uptime_s: 3600, python: '3.12.9', ffmpeg: '7.1', ffprobe: '7.1' },
  time: { now: 1795000000, utc: '', local: '', timezone: 'Australia/Brisbane', tz_posix: 'AEST-10' },
  share: { network_path: null, total_bytes: 1e12, free_bytes: 5e11, library_bytes: 3e6, cap_bytes: 200 * 1024 ** 3, clips: 10, events: 10, last_clip_at: null, last_sweep: null },
  ingest: { partial: 0, rejected: 0, stills_failed: 0 },
  pipeline: { queued: 0, processed: 10, stages: ['stills'] },
  blink: { state: 'not_configured', caps: { snapshot: false, live: false, talk: false, arm: false } },
  devices: [],
  config: { version: 3, etag: 'abc', rejection: null },
  sockets: { devices: 0, web: 1 },
};

const audit: AuditPage = {
  rows: [
    { id: 3, ts: 1795000300, user: 'fay', name: 'Parent One', role: 'family', ip: '198.51.100.20', action: 'event_patch', target: 'ev1', detail: { method: 'PATCH', status: 200, pinned: true } },
    { id: 2, ts: 1795000200, user: 'kim', name: 'kim', role: 'viewer', ip: null, action: 'event_delete', target: 'ev2', detail: { method: 'DELETE', status: 403, refused: 'admin_required' } },
    { id: 1, ts: 1795000100, user: 'fay', name: 'Parent One', role: 'family', ip: null, action: 'sign_in', target: null, detail: {} },
  ],
  next: 1,
  users: ['fay', 'kim'],
  actions: ['event_delete', 'event_patch', 'sign_in'],
  keep_days: 180,
};

function hub(): FakeHub {
  return new FakeHub()
    .on('GET /api/v1/cameras', { cameras: [camera('front', 'Front')], blink: 'ok' })
    .on('GET /api/v1/events/ev1', event({ id: 'ev1' }))
    .on('GET /api/v1/events', { events: [], next_cursor: null })
    .on('GET /api/v1/system', system)
    .on('GET /api/v1/alerts/state', alertsState())
    .on('GET /api/v1/audit', audit);
}

describe('the role model', () => {
  it('is ordered viewer < family < admin and mirrors the hub', () => {
    expect(ROLES).toEqual(['viewer', 'family', 'admin']);
    expect(atLeast('family', 'viewer') && atLeast('admin', 'family') && !atLeast('viewer', 'family')).toBe(true);
    expect(atLeast('root', 'viewer')).toBe(false);
    expect(Object.entries(NEEDS).filter(([, r]) => r === 'family').map(([k]) => k).sort()).toEqual(['export', 'pin', 'snapshot', 'snooze', 'talk']);
    expect(can('family', 'delete')).toBe(false);
    expect(canExport('family') && canExport('admin') && !canExport('viewer')).toBe(true);
  });
});

describe('a family member', () => {
  it('sees the role and name in the header, may pin but not delete', async () => {
    renderApp('/events/ev1', hub(), me('family', { name: 'Parent One' }));
    expect(await screen.findByTestId('pin')).toHaveTextContent('Pin');
    expect(screen.queryByTestId('delete')).toBeNull();
    expect(screen.getByTestId('role')).toHaveTextContent('family');
    expect(screen.getByTestId('user')).toHaveTextContent('Parent One');
  });

  it('may ask for a snapshot; a viewer is not offered one', async () => {
    renderApp('/', hub(), me('family'));
    expect(await screen.findByRole('button', { name: 'Refresh snapshot' })).toBeInTheDocument();
  });

  it('snoozes every alert from the bell menu', async () => {
    const h = hub().on('POST /api/v1/alerts/snooze', { snoozes: [{ scope: 'all', until: 1795003600, by: 'fay', by_name: 'Fay', at: 1795000000 }] });
    renderApp('/', h, me('family'));
    const menu = await screen.findByTestId('snooze-all');
    fireEvent.click(within(menu).getByRole('button', { name: 'All alerts off for 1 hour' }));
    await waitFor(() => expect(h.callsTo('POST', '/api/v1/alerts/snooze')).toHaveLength(1));
    expect(h.callsTo('POST', '/api/v1/alerts/snooze')[0]!.body).toEqual({ scope: 'all', minutes: 60 });
  });

  it('gets no Settings and no Activity', async () => {
    renderApp('/system', hub(), me('family'));
    expect(await screen.findByRole('heading', { name: 'Blink' })).toBeInTheDocument();
    expect(screen.queryByTestId('activity')).toBeNull();
    expect(within(screen.getByRole('navigation', { name: 'Main' })).queryByRole('link', { name: /Settings/ })).toBeNull();
  });
});

describe('a viewer', () => {
  it('has no snapshot button, no pin and no snooze', async () => {
    renderApp('/', hub(), me('viewer'));
    expect(await screen.findByRole('heading', { name: 'Cameras' })).toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Refresh snapshot' })).toBeNull();
    expect(screen.queryByTestId('snooze-all')).toBeNull();
    expect(screen.getByRole('button', { name: 'Live' })).toBeInTheDocument();
  });

  it('gets the System page without storage paths or display addresses (the hub leaves them out)', async () => {
    const display = {
      id: 'display-1', name: 'Hall', online: true, connected: true, last_seen: null, last_seen_ts: null, registered_at: null,
      ip: null, firmware: '0.2.2', hardware: null, reset_reason: null, caps: {}, status: null, status_at: null, health: {}, cmd_results: [],
    };
    const storage = {
      share: { path: '/share', known: true, own_mount: true, mount: { point: '/share', root: '/', fstype: 'cifs', source: '//nas/share' } },
      data: { path: '/data', known: true, own_mount: true, mount: null },
      required: true,
    };
    const asViewer = { ...system, devices: [display] };
    const asFamily = { ...system, share: { ...system.share, network_path: '\\\\nas\\share' }, storage, devices: [{ ...display, ip: '192.0.2.10' }] };

    const { unmount } = renderApp('/system', hub().on('GET /api/v1/system', asViewer), me('viewer'));
    expect(await screen.findByText('Hall')).toBeInTheDocument();
    expect(screen.getByText('0.2.2')).toBeInTheDocument();
    expect(screen.queryByText('Clips saved on')).toBeNull();
    expect(screen.queryByText('Folder')).toBeNull();
    expect(screen.queryByText('Address')).toBeNull();
    unmount();

    renderApp('/system', hub().on('GET /api/v1/system', asFamily), me('family'));
    expect(await screen.findByText('192.0.2.10')).toBeInTheDocument();
    expect(screen.getByText('Clips saved on')).toBeInTheDocument();
    expect(screen.getByText('\\\\nas\\share')).toBeInTheDocument();
  });

  it('sees who reviewed an event by display name', async () => {
    const h = hub().on('GET /api/v1/events/ev1', event({ id: 'ev1', reviewed: true, reviewed_by: ['kim', 'pat'], reviewed_by_names: ['Kim', 'Parent One'] }));
    renderApp('/events/ev1', h, me('viewer'));
    expect(await screen.findByText('Yes, by Kim, Parent One')).toBeInTheDocument();
  });
});

describe('Activity on the System page', () => {
  it('lists the audit log for admins with names, refusals and paging', async () => {
    const h = hub();
    renderApp('/system', h, me('admin'));
    const card = await screen.findByTestId('activity');
    const table = await within(card).findByRole('table');
    expect(within(table).getByText(/Reviewed or pinned an event/)).toHaveTextContent('· pinned');
    expect(within(table).getAllByText('Parent One')).toHaveLength(2);
    expect(within(table).getByText('refused 403')).toBeInTheDocument();
    fireEvent.change(within(card).getByLabelText('Who'), { target: { value: 'kim' } });
    await waitFor(() => expect(h.calls.some((c) => c.url.startsWith('/api/v1/audit') && c.url.includes('user=kim'))).toBe(true));
    fireEvent.click(within(card).getByRole('button', { name: 'Older' }));
    await waitFor(() => expect(h.calls.some((c) => c.url.includes('before=1'))).toBe(true));
  });

  it('words the rows plainly', () => {
    expect(actionText('event_delete')).toBe('Deleted an event');
    expect(actionText('push_subs_add')).toBe('push subs add');
    expect(detailText(audit.rows[1]!)).toBe('refused (admin required)');
    expect(detailText({ ...audit.rows[0]!, action: 'config_patch', detail: { sections: ['system.people', 'webapp.users'] } })).toBe('system.people, webapp.users');
  });
});

// ---- Settings, People ---------------------------------------------------------------------------------

function peopleHub(people: PersonCfg[] = []) {
  const box = { version: 1, body: configBody('e1', 1, (doc) => { (doc.system as { people?: PersonCfg[] }).people = people; }) };
  const h = hub()
    .on('GET /api/v1/config', () => box.body)
    .on('PATCH /api/v1/config', (call) => {
      box.version += 1;
      box.body = { ...box.body, etag: `e${box.version}`, version: box.version, config: applyMergePatch(box.body.config, call.body) as ConfigBody['config'] };
      return box.body;
    });
  return { h, box };
}

const PARENT: PersonCfg = { id: 'parent-one', name: 'Parent One', logins: ['pat', 'pat@example.org'], role: 'family' };

describe('Settings, People', () => {
  it('helps with ids and checks a person like the hub does', () => {
    expect(idFromName('Parent One!')).toBe('parent-one');
    expect(splitLogins('a, b;  a\nc')).toEqual(['a', 'b', 'c']);
    const d = { editing: null, id: 'x', name: 'X', logins: 'PAT', role: 'viewer' as const };
    expect(personProblem(d, [PARENT])).toMatch(/already belongs to Parent One/);
    expect(personProblem({ ...d, logins: '' }, [])).toMatch(/at least one sign-in name/);
    expect(personProblem({ ...d, id: 'Bad Id' }, [])).toMatch(/lower-case/);
    expect(personProblem({ ...d, id: 'parent-one', logins: 'z' }, [PARENT])).toMatch(/taken/);
    expect(personProblem({ ...d, logins: 'z' }, [PARENT])).toBeNull();
  });

  it('adds, edits and removes a person with one merge patch each', async () => {
    const { h, box } = peopleHub([PARENT]);
    renderApp('/settings/people', h, me('admin'));
    expect(await screen.findByTestId('person-parent-one')).toHaveTextContent('signs in as pat, pat@example.org');

    fireEvent.change(screen.getByLabelText('Name shown'), { target: { value: 'Second Kid' } });
    expect(screen.getByLabelText('Id')).toHaveValue('second-kid');
    fireEvent.change(screen.getByLabelText('Sign-in names'), { target: { value: 'kid2, kid2@example.org' } });
    fireEvent.change(screen.getByLabelText('Role'), { target: { value: 'viewer' } });
    fireEvent.click(screen.getByRole('button', { name: 'Add' }));
    expect(await screen.findByText('Added Second Kid.')).toBeInTheDocument();
    const added = h.callsTo('PATCH', '/api/v1/config')[0]!;
    expect(added.headers['If-Match']).toBe('"e1"');
    expect(added.body).toEqual({ system: { people: [PARENT, { id: 'second-kid', name: 'Second Kid', logins: ['kid2', 'kid2@example.org'], role: 'viewer' }] } });

    fireEvent.click(within(await screen.findByTestId('person-second-kid')).getByRole('button', { name: 'Edit' }));
    fireEvent.change(screen.getByLabelText('Role'), { target: { value: 'family' } });
    fireEvent.click(screen.getByRole('button', { name: 'Save' }));
    expect(await screen.findByText('Saved Second Kid.')).toBeInTheDocument();
    expect((box.body.config.system as { people: PersonCfg[] }).people[1]!.role).toBe('family');

    fireEvent.click(within(screen.getByTestId('person-parent-one')).getByRole('button', { name: 'Remove' }));
    fireEvent.click(within(await screen.findByRole('dialog')).getByRole('button', { name: 'Remove' }));
    expect(await screen.findByText('Removed Parent One.')).toBeInTheDocument();
    expect((box.body.config.system as { people: PersonCfg[] }).people.map((p) => p.id)).toEqual(['second-kid']);
  });

  it('refuses a sign-in name that belongs to someone else, without asking the hub', async () => {
    const { h } = peopleHub([PARENT]);
    renderApp('/settings/people', h, me('admin'));
    await screen.findByTestId('person-parent-one');
    fireEvent.change(screen.getByLabelText('Name shown'), { target: { value: 'Copy' } });
    fireEvent.change(screen.getByLabelText('Sign-in names'), { target: { value: 'Pat' } });
    fireEvent.click(screen.getByRole('button', { name: 'Add' }));
    expect(await screen.findByText(/“Pat” already belongs to Parent One/)).toBeInTheDocument();
    expect(h.callsTo('PATCH', '/api/v1/config')).toHaveLength(0);
  });

  it('shows the hub\'s own words when it refuses', async () => {
    const { h } = peopleHub();
    h.on('PATCH /api/v1/config', { status: 422, body: { error: 'invalid_config', detail: 'bad', errors: [{ loc: 'system.people.0.name', msg: 'too long' }] } });
    renderApp('/settings/people', h, me('admin'));
    fireEvent.change(await screen.findByLabelText('Name shown'), { target: { value: 'Someone' } });
    fireEvent.change(screen.getByLabelText('Sign-in names'), { target: { value: 'someone' } });
    fireEvent.click(screen.getByRole('button', { name: 'Add' }));
    expect(await screen.findByText('system.people.0.name: too long')).toBeInTheDocument();
  });
});
