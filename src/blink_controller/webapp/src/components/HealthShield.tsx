import { NavLink } from 'react-router';
import { levelText, shieldLevel, shieldTitle } from '../lib/health';
import { useHealth } from '../state/health';

/** A small shield, drawn inline so nothing is fetched and it takes the text colour. */
export function ShieldIcon({ size = 18 }: { size?: number }) {
  return (
    <svg width={size} height={size} viewBox="0 0 24 24" aria-hidden="true" focusable="false" fill="currentColor">
      <path d="M12 2 4 5v6.1c0 5 3.4 9.6 8 10.9 4.6-1.3 8-5.9 8-10.9V5l-8-3Zm0 2.15 6 2.25v4.7c0 3.9-2.5 7.6-6 8.8-3.5-1.2-6-4.9-6-8.8V6.4l6-2.25Z" />
    </svg>
  );
}

/** The header's health shield (every role): neutral, amber or red; a link to the Health card on the System page. */
export function HealthShield() {
  const health = useHealth();
  const level = shieldLevel(health.data);
  const title = shieldTitle(health.data);
  return (
    <NavLink
      to="/system#health"
      className={`health-shield health-${level}`}
      title={title}
      aria-label={`${title}. Open the Health card.`}
      data-testid="health-shield"
      data-level={level}
    >
      <ShieldIcon />
      <span className="sr-only">{levelText(level)}</span>
    </NavLink>
  );
}
