import { fireEvent, screen, waitFor } from '@testing-library/react';
import { describe, expect, it } from 'vitest';
import schemaJson from '../../../contract/config.schema.json';
import { configBody, me } from './fixtures';
import { FakeHub, renderApp } from './harness';

const DAYS = 'cfg-system-retention-detection_days';

function input(id: string): HTMLInputElement {
  const el = document.getElementById(id);
  if (!(el instanceof HTMLInputElement)) throw new Error(`no input #${id}`);
  return el;
}

function setup() {
  const hub = new FakeHub().on('GET /api/v1/config/schema', schemaJson).on('GET /api/v1/cameras', { cameras: [], blink: 'not_configured' });
  let current = configBody('A', 3);
  hub.on('GET /api/v1/config', () => ({ status: 200, body: current, headers: { ETag: `"${current.etag}"` } }));
  return {
    hub,
    setCurrent(body: ReturnType<typeof configBody>) {
      current = body;
    },
  };
}

describe('the configuration editor', () => {
  it('saves a merge patch with If-Match', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', configBody('B', 4, (d) => (d.system.retention.detection_days = 14)));
    renderApp('/settings/config', hub, me('admin'));
    await waitFor(() => expect(input(DAYS).value).toBe('10'));
    fireEvent.change(input(DAYS), { target: { value: '14' } });
    expect(screen.getByText('1 unsaved change')).toBeInTheDocument();
    fireEvent.click(screen.getByTestId('save-config'));
    expect(await screen.findByText('Saved. The configuration is now version 4.')).toBeInTheDocument();
    const [patch] = hub.callsTo('PATCH', '/api/v1/config');
    expect(patch!.headers['If-Match']).toBe('"A"');
    expect(patch!.body).toEqual({ system: { retention: { detection_days: 14 } } });
  });

  it('on 412 shows the version someone else saved, and can put my change back on top', async () => {
    const { hub, setCurrent } = setup();
    let patches = 0;
    hub.on('PATCH /api/v1/config', (call) => {
      patches++;
      if (call.headers['If-Match'] === '"A"') return { status: 412, body: { error: 'etag_mismatch', detail: 'the configuration changed; fetch it again', etag: 'B' } };
      return configBody('C', 5, (d) => {
        d.system.retention.detection_days = 14;
        d.system.push_events = true;
      });
    });
    renderApp('/settings/config', hub, me('admin'));
    await waitFor(() => expect(input(DAYS).value).toBe('10'));
    fireEvent.change(input(DAYS), { target: { value: '14' } });

    // Meanwhile someone else saved version 4 (push_events on).
    setCurrent(configBody('B', 4, (d) => (d.system.push_events = true)));
    fireEvent.click(screen.getByTestId('save-config'));

    expect(await screen.findByText('Someone else saved first.')).toBeInTheDocument();
    expect(screen.getByText(/The page now shows version 4/)).toBeInTheDocument();
    expect(input(DAYS).value).toBe('10'); // their version, not mine
    expect((document.getElementById('cfg-system-push_events') as HTMLInputElement).checked).toBe(true);

    fireEvent.click(screen.getByRole('button', { name: 'Put my changes back' }));
    expect(input(DAYS).value).toBe('14');
    expect((document.getElementById('cfg-system-push_events') as HTMLInputElement).checked).toBe(true); // theirs kept
    fireEvent.click(screen.getByTestId('save-config'));
    expect(await screen.findByText('Saved. The configuration is now version 5.')).toBeInTheDocument();
    const calls = hub.callsTo('PATCH', '/api/v1/config');
    expect(patches).toBe(2);
    expect(calls[1]!.headers['If-Match']).toBe('"B"');
    expect(calls[1]!.body).toEqual({ system: { retention: { detection_days: 14 } } });
  });

  it('shows the hub validation errors next to the field', async () => {
    const { hub } = setup();
    hub.on('PATCH /api/v1/config', {
      status: 422,
      body: {
        error: 'invalid_config',
        detail: 'system.retention.detection_days: Input should be less than 365',
        errors: [{ loc: 'system.retention.detection_days', msg: 'Input should be less than 365', type: 'less_than' }],
      },
    });
    renderApp('/settings/config', hub, me('admin'));
    await waitFor(() => expect(input(DAYS).value).toBe('10'));
    fireEvent.change(input(DAYS), { target: { value: '400' } });
    fireEvent.click(screen.getByTestId('save-config'));
    const errs = await screen.findAllByText('Input should be less than 365');
    expect(errs.some((e) => e.closest('.field')?.querySelector(`#${DAYS}`))).toBe(true);
    expect(input(DAYS)).toHaveAttribute('aria-invalid', 'true');
    // Editing the field clears the hub's complaint about it.
    fireEvent.change(input(DAYS), { target: { value: '20' } });
    await waitFor(() => expect(screen.queryAllByText('Input should be less than 365').filter((e) => e.closest('.field'))).toHaveLength(0));
  });

  it('blocks saving while the form sees a mistake', async () => {
    const { hub } = setup();
    renderApp('/settings/config', hub, me('admin'));
    await waitFor(() => expect(input(DAYS).value).toBe('10'));
    fireEvent.change(input(DAYS), { target: { value: '0' } });
    expect(await screen.findByText('At least 1.')).toBeInTheDocument();
    expect(screen.getByTestId('save-config')).toBeDisabled();
  });

  it('offers to load a newer version saved elsewhere while I edit', async () => {
    const { hub, setCurrent } = setup();
    const { live } = renderApp('/settings/config', hub, me('admin'));
    await waitFor(() => expect(input(DAYS).value).toBe('10'));
    fireEvent.change(input(DAYS), { target: { value: '12' } });
    setCurrent(configBody('B', 4, (d) => (d.system.retention.alert_days = 45)));
    live.send({ t: 'config_changed', etag: 'B' });
    expect(await screen.findByText('Someone else saved a newer version.')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Load the newer version' }));
    expect(await screen.findByText('You loaded the newer version.')).toBeInTheDocument();
    expect(input('cfg-system-retention-alert_days').value).toBe('45');
    fireEvent.click(screen.getByRole('button', { name: 'Put my changes back' }));
    expect(input(DAYS).value).toBe('12');
    expect(input('cfg-system-retention-alert_days').value).toBe('45');
  });
});
