import { describe, expect, it } from 'vitest';
import schemaJson from '../../../contract/config.schema.json';
import type { JsonSchema } from '../api/types';
import { configBody } from '../test/fixtures';
import { classify, labelFor, makeDefault, resolve, validate } from './schema';

// The real contract, so a schema change that the form cannot handle shows up here.
const root = schemaJson as unknown as JsonSchema;
const prop = (...keys: string[]): JsonSchema => {
  let node: JsonSchema = root;
  for (const k of keys) node = resolve(node, root).properties![k]!;
  return node;
};

describe('the form reads the hub schema', () => {
  it('picks a control for every kind of node', () => {
    expect(classify(prop('system'), root).k).toBe('object');
    expect(classify(prop('system', 'timezone'), root).k).toBe('string');
    expect(classify(prop('system', 'cameras'), root).k).toBe('objectList');
    expect(classify(prop('system', 'push_events'), root).k).toBe('boolean');
    expect(classify(prop('system', 'retention'), root).k).toBe('object');
    expect(classify(prop('system', 'retention', 'share_cap_gb'), root)).toMatchObject({ k: 'number', integer: false });
    expect(classify(prop('system', 'card', 'keep_days'), root)).toMatchObject({ k: 'number', integer: true });
    expect(classify(prop('esp_devices'), root)).toMatchObject({ k: 'map', keyPattern: '^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$' });
    expect(classify(prop('webapp', 'users'), root).k).toBe('map');
    expect(classify(prop('webapp', 'roles', 'admin'), root).k).toBe('stringOrList');
    expect(classify(prop('webapp', 'default_role'), root).k).toBe('enum');
    expect(classify(prop('webapp', 'trusted_proxies'), root).k).toBe('primitiveList');
    const rule = resolve(prop('system', 'alert_rules'), root).items!;
    expect(classify(resolve(rule, root).properties!.notify_on!, root).k).toBe('enumList');
    expect(classify(resolve(rule, root).properties!.snooze_until!, root).k).toBe('nullable');
    const zone = resolve(resolve(prop('system', 'zones'), root).items!, root);
    expect(classify(zone.properties!.polygon!, root).k).toBe('json'); // tuples: edited as JSON for now (zone editor is M4)
  });

  it('accepts the hub default document', () => {
    expect(validate(configBody('e', 1).config, root, root)).toEqual([]);
  });

  it('finds the mistakes the hub would refuse, at the hub paths', () => {
    const doc = configBody('e', 1, (d) => {
      d.system.cameras[0]!.id = 'Front Door';
      d.system.retention.detection_days = 0;
      d.system.card.cleanup_window = '3am';
      (d.esp_devices as Record<string, unknown>)['bad key!'] = makeDefault(resolve(prop('esp_devices'), root).patternProperties!['^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$']!, root);
    }).config;
    const errors = validate(doc, root, root);
    const paths = errors.map((e) => e.path);
    expect(paths).toContain('system.cameras.0.id');
    expect(paths).toContain('system.retention.detection_days');
    expect(paths).toContain('system.card.cleanup_window');
    expect(paths).toContain('esp_devices.bad key!');
    expect(errors.find((e) => e.path === 'system.card.cleanup_window')!.msg).toMatch(/HH:MM-HH:MM/);
  });

  it('makes new items from defaults, with required fields to fill', () => {
    const cam = makeDefault(resolve(prop('system', 'cameras'), root).items!, root);
    expect(cam).toEqual({ id: '', name: '', blink_name: '', type: 'camera', order: 0, visible: true, blink_id: '',
      highlights: { doorbell: { on: true, s: 30 }, motion: { on: true, s: 30 }, clip: { on: true, s: 30 } }, talk_gain_db: null });
    const errs = validate([cam], prop('system', 'cameras'), root, ['system', 'cameras']).map((e) => e.path);
    expect(errs).toEqual(['system.cameras.0.id', 'system.cameras.0.name']);
  });

  it('labels plainly', () => {
    expect(labelFor('on_request_min_gap_s')).toBe('On request min gap (seconds)');
    expect(labelFor('share_cap_gb')).toBe('Share cap (GB)');
    expect(labelFor('esp_devices')).toBe('Displays');
  });
});
