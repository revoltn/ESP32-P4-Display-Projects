import { useState } from 'react';
import { api, describeError } from '../../api/endpoints';
import type { ConfigDoc } from '../../api/types';
import { Badge, ErrorNotice, Loading, Notice, useConfirm } from '../../components/ui';
import { bytes } from '../../lib/format';
import { listChanges } from '../../lib/mergePatch';
import { formatTs } from '../../lib/time';
import { useLive } from '../../state/live';
import { useSession } from '../../state/session';
import { useDebounced, useResource } from '../../state/useResource';
import { ChangeList } from './ConfigEditor';

function strip(doc: unknown): Record<string, unknown> {
  const { version: _v, ...rest } = (doc ?? {}) as Record<string, unknown>;
  return rest;
}

export function History() {
  const { timeZone } = useSession();
  const versions = useResource(() => api.configHistory(), []);
  const [viewing, setViewing] = useState<null | { version: number; doc?: ConfigDoc; current?: ConfigDoc; error?: unknown }>(null);
  const [result, setResult] = useState<{ kind: 'ok' | 'error'; text: string } | null>(null);
  const confirm = useConfirm();
  const refetch = useDebounced(() => versions.reload(true), 300);
  useLive((s) => {
    if (s.t === 'config_changed' || s.t === 'resync') refetch();
  });

  const view = async (version: number) => {
    if (viewing?.version === version) return setViewing(null);
    setViewing({ version });
    try {
      const [old, cur] = await Promise.all([api.configVersion(version), api.config()]);
      setViewing({ version, doc: old.config, current: cur.config });
    } catch (error) {
      setViewing({ version, error });
    }
  };

  const rollback = (version: number) =>
    confirm.ask(
      `Go back to version ${version}?`,
      'Its settings become current again, saved as a new version. Nothing is lost: the version in force now stays in the history.',
      'Go back',
      async () => {
        setResult(null);
        try {
          const body = await api.rollback(version);
          setResult({ kind: 'ok', text: `Done. Version ${body.version} is now current, with the settings of version ${version}.` });
          setViewing(null);
          versions.reload(true);
        } catch (err) {
          setResult({ kind: 'error', text: describeError(err) });
        }
      },
    );

  if (versions.error && !versions.data) return <ErrorNotice error={versions.error} retry={() => versions.reload(false)} what="the history" />;
  if (!versions.data) return <Loading what="the history" />;
  return (
    <div>
      <p className="muted">Every save is kept as a numbered version (the newest 50). Going back saves the old settings as a new version.</p>
      {result && <Notice kind={result.kind} onClose={() => setResult(null)}>{result.text}</Notice>}
      <ul className="history">
        {versions.data.map((v) => {
          const changes = viewing?.version === v.version && viewing.doc && viewing.current ? listChanges(strip(viewing.current), strip(viewing.doc)) : null;
          return (
            <li key={v.version} className="history-row" data-testid={`version-${v.version}`}>
              <div className="history-head">
                <strong>Version {v.version}</strong>
                {v.current && <Badge tone="ok">current</Badge>}
                <span className="muted">
                  {formatTs(v.saved_at, timeZone)} · {bytes(v.bytes)}
                </span>
                <span className="history-actions">
                  {!v.current && (
                    <>
                      <button type="button" className="btn btn-small" onClick={() => void view(v.version)}>
                        {viewing?.version === v.version ? 'Hide changes' : 'Show changes'}
                      </button>
                      <button type="button" className="btn btn-small" onClick={() => rollback(v.version)}>
                        Go back to this
                      </button>
                    </>
                  )}
                </span>
              </div>
              {viewing?.version === v.version && (
                <div className="history-body">
                  {viewing.error ? (
                    <Notice kind="error">{describeError(viewing.error)}</Notice>
                  ) : !changes ? (
                    <Loading />
                  ) : changes.length === 0 ? (
                    <p className="muted">Same settings as now.</p>
                  ) : (
                    <>
                      <p className="small muted">Going back would change:</p>
                      <ChangeList changes={changes} />
                    </>
                  )}
                </div>
              )}
            </li>
          );
        })}
      </ul>
      {confirm.dialog}
    </div>
  );
}
