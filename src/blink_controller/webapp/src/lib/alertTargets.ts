// Alert targets: a service form that builds the Apprise address in the browser. The address holds
// a secret (a bot token, a password), so it goes to the hub's secret store (PUT /secrets/{name}) and
// is never shown again; the configuration only names the secret. The address formats are the ones
// Apprise 2.2 documents for each service (apprise/plugins/*.py in the hub's environment).

export type ServiceId = 'telegram' | 'slack' | 'discord' | 'ntfy' | 'email' | 'raw';

export interface FieldDef {
  key: string;
  label: string;
  type?: 'text' | 'password' | 'number' | 'select';
  required?: boolean;
  placeholder?: string;
  help?: string;
  options?: { value: string; label: string }[];
  /** Holds a secret: shown as dots and never put anywhere but the secret store. */
  secret?: boolean;
  initial?: string;
}

export type Built = { ok: true; url: string } | { ok: false; field: string; error: string };

export interface ServiceDef {
  id: ServiceId;
  label: string;
  help: string;
  fields: FieldDef[];
  build(values: Record<string, string>): Built;
}

const fail = (field: string, error: string): Built => ({ ok: false, field, error });
const enc = encodeURIComponent;

function required(values: Record<string, string>, defs: FieldDef[]): Built | null {
  for (const f of defs) {
    if (f.required && !(values[f.key] ?? '').trim()) return fail(f.key, `${f.label} is needed.`);
  }
  return null;
}

const TELEGRAM: FieldDef[] = [
  { key: 'token', label: 'Bot token', type: 'password', secret: true, required: true, placeholder: '123456789:AAE…', help: 'From @BotFather when you create the bot.' },
  { key: 'chat', label: 'Chat id', required: true, placeholder: '123456789', help: 'Your chat id or a group id (negative). Message the bot once first so it may write to you.' },
];
const SLACK: FieldDef[] = [
  { key: 'token', label: 'Bot token', type: 'password', secret: true, required: true, placeholder: 'xoxb-…', help: 'The Bot User OAuth Token of your Slack app (needs chat:write; invite the bot to the channel).' },
  { key: 'channel', label: 'Channel', required: true, placeholder: 'alerts', help: 'A channel name or a channel id such as C0123456789.' },
];
const DISCORD: FieldDef[] = [
  { key: 'webhook', label: 'Webhook address', type: 'password', secret: true, required: true, placeholder: 'https://discord.com/api/webhooks/…', help: 'Channel settings, Integrations, Webhooks, Copy Webhook URL.' },
];
const NTFY: FieldDef[] = [
  { key: 'topic', label: 'Topic', required: true, placeholder: 'my-hub-alerts', help: 'Anyone who knows a topic on ntfy.sh can read it: make it long and hard to guess.' },
  { key: 'server', label: 'Server (optional)', placeholder: 'ntfy.example.org', help: 'Leave empty for ntfy.sh. Start with http:// for a server without https.' },
  { key: 'token', label: 'Access token (optional)', type: 'password', secret: true, help: 'For a protected topic.' },
];
const EMAIL: FieldDef[] = [
  { key: 'host', label: 'SMTP server', required: true, placeholder: 'smtp.example.org' },
  { key: 'port', label: 'Port', type: 'number', initial: '587' },
  {
    key: 'security',
    label: 'Security',
    type: 'select',
    initial: 'starttls',
    options: [
      { value: 'starttls', label: 'STARTTLS (port 587)' },
      { value: 'ssl', label: 'SSL/TLS (port 465)' },
    ],
  },
  { key: 'user', label: 'User name', placeholder: 'alerts@example.org' },
  { key: 'password', label: 'Password', type: 'password', secret: true },
  { key: 'from', label: 'From address (optional)', placeholder: 'alerts@example.org' },
  { key: 'to', label: 'Send to', required: true, placeholder: 'you@example.org' },
];
const RAW: FieldDef[] = [
  {
    key: 'url',
    label: 'Apprise address',
    type: 'password',
    secret: true,
    required: true,
    placeholder: 'service://…',
    help: 'Any address from the Apprise service list, for example pover://user@token or json://host/path.',
  },
];

const EMAIL_ADDRESS = /^[^\s@]+@[^\s@]+\.[^\s@]+$/;

export const SERVICES: ServiceDef[] = [
  {
    id: 'telegram',
    label: 'Telegram',
    help: 'A bot you made with @BotFather sends to your chat.',
    fields: TELEGRAM,
    build(v) {
      const missing = required(v, TELEGRAM);
      if (missing) return missing;
      const token = v.token!.trim();
      const chat = v.chat!.trim();
      if (!/^\d+:[A-Za-z0-9_-]+$/.test(token)) return fail('token', 'A Telegram bot token looks like 123456789:AAE… (digits, a colon, letters).');
      if (!/^-?\d+$|^@[A-Za-z0-9_]+$/.test(chat)) return fail('chat', 'A chat id is a number (negative for groups), or @channelname.');
      return { ok: true, url: `tgram://${token}/${chat.startsWith('@') ? enc(chat) : chat}` };
    },
  },
  {
    id: 'slack',
    label: 'Slack',
    help: 'A Slack app with a bot token posts to a channel.',
    fields: SLACK,
    build(v) {
      const missing = required(v, SLACK);
      if (missing) return missing;
      const token = v.token!.trim();
      const channel = v.channel!.trim().replace(/^#/, '');
      if (!/^xox[bp]-[A-Za-z0-9-]+$/.test(token)) return fail('token', 'A Slack token starts with xoxb- (a bot token).');
      if (!/^[A-Za-z0-9._-]+$/.test(channel)) return fail('channel', 'Use a channel name without spaces, or a channel id.');
      const isId = /^[CGD][A-Z0-9]{8,}$/.test(channel);
      return { ok: true, url: `slack://${token}/${isId ? channel : enc(`#${channel}`)}` };
    },
  },
  {
    id: 'discord',
    label: 'Discord',
    help: 'A channel webhook.',
    fields: DISCORD,
    build(v) {
      const missing = required(v, DISCORD);
      if (missing) return missing;
      const text = v.webhook!.trim();
      const m =
        /^https:\/\/(?:[a-z]+\.)?discord(?:app)?\.com\/api\/(?:v\d+\/)?webhooks\/(\d+)\/([A-Za-z0-9_-]+)\/?(?:\?.*)?$/.exec(text) ??
        /^(\d+)\/([A-Za-z0-9_-]+)$/.exec(text);
      if (!m) return fail('webhook', 'Paste the webhook address from Discord (https://discord.com/api/webhooks/…).');
      return { ok: true, url: `discord://${m[1]}/${m[2]}` };
    },
  },
  {
    id: 'ntfy',
    label: 'ntfy',
    help: 'Push to the ntfy app on a phone, through ntfy.sh or your own server.',
    fields: NTFY,
    build(v) {
      const missing = required(v, NTFY);
      if (missing) return missing;
      const topic = v.topic!.trim();
      if (!/^[A-Za-z0-9_-]{1,64}$/.test(topic)) return fail('topic', 'A topic has letters, digits, - and _ only (up to 64).');
      let server = (v.server ?? '').trim();
      const token = (v.token ?? '').trim();
      if (!server) {
        if (token) return fail('server', 'An access token needs the server it belongs to.');
        return { ok: true, url: `ntfys://${topic}` };
      }
      const schema = /^http:\/\//i.test(server) ? 'ntfy' : 'ntfys';
      server = server.replace(/^https?:\/\//i, '').replace(/\/+$/, '');
      if (!/^[A-Za-z0-9.-]+(:\d{1,5})?$/.test(server)) return fail('server', 'Use a host name, optionally with :port.');
      return { ok: true, url: `${schema}://${token ? `${enc(token)}@` : ''}${server}/${topic}` };
    },
  },
  {
    id: 'email',
    label: 'E-mail',
    help: 'Sent through an SMTP server you can use (your provider, or a relay).',
    fields: EMAIL,
    build(v) {
      const missing = required(v, EMAIL);
      if (missing) return missing;
      const host = v.host!.trim();
      const port = (v.port ?? '').trim() || '587';
      const to = v.to!.trim();
      const from = (v.from ?? '').trim();
      if (!/^[A-Za-z0-9.-]+$/.test(host)) return fail('host', 'Use the server name only, for example smtp.example.org.');
      if (!/^\d{1,5}$/.test(port) || Number(port) < 1 || Number(port) > 65535) return fail('port', 'A port is a number from 1 to 65535.');
      if (!EMAIL_ADDRESS.test(to)) return fail('to', 'That does not look like an e-mail address.');
      if (from && !EMAIL_ADDRESS.test(from)) return fail('from', 'That does not look like an e-mail address.');
      const user = (v.user ?? '').trim();
      const password = v.password ?? '';
      const auth = user ? `${enc(user)}${password ? `:${enc(password)}` : ''}@` : '';
      const mode = v.security === 'ssl' ? 'ssl' : 'starttls';
      const params = `mode=${mode}${from ? `&from=${enc(from)}` : ''}`;
      return { ok: true, url: `mailtos://${auth}${host}:${port}/${enc(to)}?${params}` };
    },
  },
  {
    id: 'raw',
    label: 'Apprise address',
    help: 'Any other service Apprise supports: paste its address.',
    fields: RAW,
    build(v) {
      const missing = required(v, RAW);
      if (missing) return missing;
      const url = v.url!.trim();
      if (!/^[A-Za-z][A-Za-z0-9+.-]*:\/\/\S+$/.test(url)) return fail('url', 'An Apprise address looks like service://… with no spaces.');
      return { ok: true, url };
    },
  },
];

export function serviceById(id: ServiceId): ServiceDef {
  return SERVICES.find((s) => s.id === id)!;
}

export function initialValues(service: ServiceDef): Record<string, string> {
  return Object.fromEntries(service.fields.map((f) => [f.key, f.initial ?? '']));
}

export const TARGET_NAME = /^[A-Za-z0-9_-]{1,32}$/;

export function secretNameFor(target: string): string {
  return `alert_${target}`;
}

/** Why a new target's name will not do, or null. */
export function targetNameError(name: string, taken: string[]): string | null {
  const n = name.trim();
  if (!n) return 'Give the target a name.';
  if (!TARGET_NAME.test(n)) return 'Use letters, digits, - and _ (up to 32).';
  if (taken.includes(n)) return 'A target with this name exists.';
  return null;
}
