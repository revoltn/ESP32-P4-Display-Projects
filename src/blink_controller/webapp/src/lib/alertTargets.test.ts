import { describe, expect, it } from 'vitest';
import { SERVICES, initialValues, secretNameFor, serviceById, targetNameError, type ServiceId } from './alertTargets';

function url(id: ServiceId, values: Record<string, string>): string {
  const service = serviceById(id);
  const built = service.build({ ...initialValues(service), ...values });
  if (!built.ok) throw new Error(`${id}: ${built.field}: ${built.error}`);
  return built.url;
}

function refused(id: ServiceId, values: Record<string, string>) {
  const service = serviceById(id);
  const built = service.build({ ...initialValues(service), ...values });
  if (built.ok) throw new Error('expected a refusal');
  return built;
}

describe('building the Apprise address in the browser', () => {
  it('Telegram: tgram://token/chat', () => {
    expect(url('telegram', { token: '123456789:AAEfake-token_x', chat: '-1001234' })).toBe('tgram://123456789:AAEfake-token_x/-1001234');
    expect(url('telegram', { token: '1:abc', chat: '@mychannel' })).toBe('tgram://1:abc/%40mychannel');
    expect(refused('telegram', { token: 'not a token', chat: '1' }).field).toBe('token');
    expect(refused('telegram', { token: '1:abc', chat: 'my chat' }).field).toBe('chat');
    expect(refused('telegram', { token: '', chat: '1' })).toMatchObject({ field: 'token', error: 'Bot token is needed.' });
  });

  it('Slack: a bot token and a channel name or id', () => {
    expect(url('slack', { token: 'xoxb-1234-abcd', channel: '#alerts' })).toBe('slack://xoxb-1234-abcd/%23alerts');
    expect(url('slack', { token: 'xoxb-1234-abcd', channel: 'alerts' })).toBe('slack://xoxb-1234-abcd/%23alerts');
    expect(url('slack', { token: 'xoxb-1234-abcd', channel: 'C0123456789' })).toBe('slack://xoxb-1234-abcd/C0123456789');
    expect(refused('slack', { token: 'abc', channel: 'x' }).field).toBe('token');
    expect(refused('slack', { token: 'xoxb-1', channel: 'two words' }).field).toBe('channel');
  });

  it('Discord: from the webhook address or "id/token"', () => {
    expect(url('discord', { webhook: 'https://discord.com/api/webhooks/123456/AbC-d_e' })).toBe('discord://123456/AbC-d_e');
    expect(url('discord', { webhook: 'https://canary.discord.com/api/v10/webhooks/9/xyz/' })).toBe('discord://9/xyz');
    expect(url('discord', { webhook: '123/tok' })).toBe('discord://123/tok');
    expect(refused('discord', { webhook: 'https://example.org/hook' }).field).toBe('webhook');
  });

  it('ntfy: ntfy.sh by default, or a server with an optional token; http means no TLS', () => {
    expect(url('ntfy', { topic: 'my-topic' })).toBe('ntfys://my-topic');
    expect(url('ntfy', { topic: 't1', server: 'ntfy.example.org' })).toBe('ntfys://ntfy.example.org/t1');
    expect(url('ntfy', { topic: 't1', server: 'http://10.0.0.5:8080/' })).toBe('ntfy://10.0.0.5:8080/t1');
    expect(url('ntfy', { topic: 't1', server: 'ntfy.example.org', token: 'tk_abc' })).toBe('ntfys://tk_abc@ntfy.example.org/t1');
    expect(refused('ntfy', { topic: 't1', token: 'tk_abc' }).field).toBe('server');
    expect(refused('ntfy', { topic: 'bad topic' }).field).toBe('topic');
  });

  it('e-mail: mailtos with encoded user and password, the recipient, a mode and an optional From', () => {
    expect(url('email', { host: 'smtp.example.org', user: 'me@example.org', password: 'p@ss/word', to: 'you@example.org' })).toBe(
      'mailtos://me%40example.org:p%40ss%2Fword@smtp.example.org:587/you%40example.org?mode=starttls',
    );
    expect(url('email', { host: 'smtp.example.org', port: '465', security: 'ssl', to: 'you@example.org', from: 'hub@example.org' })).toBe(
      'mailtos://smtp.example.org:465/you%40example.org?mode=ssl&from=hub%40example.org',
    );
    expect(refused('email', { host: 'smtp.example.org', to: 'nope' }).field).toBe('to');
    expect(refused('email', { host: 'smtp.example.org', to: 'a@b.co', port: '99999' }).field).toBe('port');
    expect(refused('email', { host: 'smtp example', to: 'a@b.co' }).field).toBe('host');
  });

  it('a raw Apprise address goes through untouched, if it looks like one', () => {
    expect(url('raw', { url: '  pover://user@token  ' })).toBe('pover://user@token');
    expect(refused('raw', { url: 'not an address' }).field).toBe('url');
  });

  it('has a form for every service, with secret fields marked', () => {
    expect(SERVICES.map((s) => s.id)).toEqual(['telegram', 'slack', 'discord', 'ntfy', 'email', 'raw']);
    for (const s of SERVICES) expect(s.fields.some((f) => f.secret), s.id).toBe(true);
  });
});

describe('target names', () => {
  it('are checked', () => {
    expect(targetNameError('phone', [])).toBeNull();
    expect(targetNameError('', [])).toMatch(/name/);
    expect(targetNameError('my phone', [])).toMatch(/letters/);
    expect(targetNameError('x'.repeat(33), [])).toMatch(/32/);
    expect(targetNameError('phone', ['phone'])).toMatch(/exists/);
    expect(secretNameFor('phone')).toBe('alert_phone');
  });
});
