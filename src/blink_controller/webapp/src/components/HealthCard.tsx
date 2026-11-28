import { levelText, shieldTitle } from '../lib/health';
import { ago, formatTs } from '../lib/time';
import { useHealth } from '../state/health';
import { ErrorNotice, Loading } from './ui';
import { ShieldIcon } from './HealthShield';

/** The Health card on the System page: every check of the hub's health watch, its level, one sentence and since when. */
export function HealthCard({ timeZone }: { timeZone: string }) {
  const health = useHealth();
  const h = health.data;
  return (
    <section className="card health-card" id="health" data-testid="health-card">
      <div className="card-head">
        <h2>
          <span className={`health-shield health-${h ? h.level : 'unknown'}`} aria-hidden="true">
            <ShieldIcon size={18} />
          </span>{' '}
          Health
        </h2>
        {h && <span className="small muted">{h.checked_at ? `checked ${ago(h.checked_at)}` : 'first check within a minute of the start'}</span>}
      </div>
      {health.error && !h ? <ErrorNotice error={health.error} retry={() => health.reload(false)} what="the health checks" /> : null}
      {!h ? (
        <Loading what="health checks" />
      ) : (
        <>
          <p className="muted small">
            {shieldTitle(h)}.{' '}
            {h.alerts ? 'A change is sent as an alert, and again when it clears.' : 'Alerts for these are switched off (system.health.enabled).'}
          </p>
          <ul className="health-list">
            {h.checks.map((c) => (
              <li key={c.id} className={`health-row health-row-${c.level}`} data-testid={`health-${c.id}`} data-level={c.level}>
                <span className={`badge badge-${c.level === 'ok' ? 'ok' : c.level === 'warn' ? 'warn' : c.level === 'bad' ? 'bad' : 'neutral'}`}>
                  {levelText(c.level)}
                </span>
                <span className="health-text">
                  <strong>{c.title}</strong> <span>{c.text}</span>
                  {c.since && (c.level === 'warn' || c.level === 'bad' || c.level === 'ok') ? (
                    <span className="muted small" title={formatTs(c.since, timeZone, 'long')}>
                      {' '}
                      · since {formatTs(c.since, timeZone)} ({ago(c.since)})
                    </span>
                  ) : null}
                </span>
              </li>
            ))}
          </ul>
        </>
      )}
    </section>
  );
}
