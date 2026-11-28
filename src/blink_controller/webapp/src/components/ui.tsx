import { useEffect, useId, useRef, useState, type ReactNode } from 'react';
import { describeError } from '../api/endpoints';

export function Notice({ kind = 'info', title, children, onClose }: {
  kind?: 'info' | 'ok' | 'warn' | 'error';
  title?: string;
  children?: ReactNode;
  onClose?: () => void;
}) {
  return (
    <div className={`notice notice-${kind}`} role={kind === 'error' ? 'alert' : 'status'}>
      <div className="notice-body">
        {title && <strong className="notice-title">{title}</strong>}
        {children && <div>{children}</div>}
      </div>
      {onClose && (
        <button type="button" className="btn-plain notice-close" onClick={onClose} aria-label="Dismiss">
          ×
        </button>
      )}
    </div>
  );
}

export function ErrorNotice({ error, retry, what }: { error: unknown; retry?: () => void; what?: string }) {
  return (
    <Notice kind="error" title={what ? `Could not load ${what}.` : undefined}>
      {describeError(error)}{' '}
      {retry && (
        <button type="button" className="btn-link" onClick={retry}>
          Try again
        </button>
      )}
    </Notice>
  );
}

export function Loading({ what }: { what?: string }) {
  return (
    <p className="muted loading" aria-live="polite">
      Loading{what ? ` ${what}` : ''}…
    </p>
  );
}

export function Badge({ tone = 'neutral', children, title }: { tone?: 'neutral' | 'ok' | 'warn' | 'bad' | 'info'; children: ReactNode; title?: string }) {
  return (
    <span className={`badge badge-${tone}`} title={title}>
      {children}
    </span>
  );
}

/** A modal dialog on the native <dialog> element. */
export function Dialog({ open, title, onClose, children, actions, dismissable = true }: {
  open: boolean;
  title: string;
  onClose: () => void;
  children: ReactNode;
  actions?: ReactNode;
  dismissable?: boolean;
}) {
  const ref = useRef<HTMLDialogElement>(null);
  const titleId = useId();
  useEffect(() => {
    const d = ref.current;
    if (!d) return;
    if (open && !d.open) {
      if (typeof d.showModal === 'function') d.showModal();
      else d.setAttribute('open', '');
    } else if (!open && d.open) {
      if (typeof d.close === 'function') d.close();
      else d.removeAttribute('open');
    }
  }, [open]);
  return (
    <dialog
      ref={ref}
      className="dialog"
      aria-labelledby={titleId}
      onCancel={(e) => {
        e.preventDefault();
        if (dismissable) onClose();
      }}
    >
      {open && (
        <div className="dialog-inner">
          <h2 id={titleId}>{title}</h2>
          <div className="dialog-body">{children}</div>
          <div className="dialog-actions">{actions}</div>
        </div>
      )}
    </dialog>
  );
}

/** A button that asks before doing something that cannot be undone. */
export function useConfirm() {
  const [pending, setPending] = useState<null | { title: string; text: ReactNode; confirm: string; run: () => void }>(null);
  const ask = (title: string, text: ReactNode, confirm: string, run: () => void) => setPending({ title, text, confirm, run });
  const dialog = (
    <Dialog
      open={pending !== null}
      title={pending?.title ?? ''}
      onClose={() => setPending(null)}
      actions={
        <>
          <button type="button" className="btn" onClick={() => setPending(null)}>
            Cancel
          </button>
          <button
            type="button"
            className="btn btn-danger"
            onClick={() => {
              const p = pending;
              setPending(null);
              p?.run();
            }}
          >
            {pending?.confirm}
          </button>
        </>
      }
    >
      {pending?.text}
    </Dialog>
  );
  return { ask, dialog };
}

export function CopyButton({ text, label = 'Copy' }: { text: string; label?: string }) {
  const [done, setDone] = useState(false);
  return (
    <button
      type="button"
      className="btn"
      onClick={async () => {
        try {
          await navigator.clipboard.writeText(text);
          setDone(true);
          setTimeout(() => setDone(false), 2000);
        } catch {
          setDone(false);
        }
      }}
    >
      {done ? 'Copied' : label}
    </button>
  );
}

export function Meter({ value, label, warnAt = 85 }: { value: number | null; label: string; warnAt?: number }) {
  if (value === null) return null;
  const tone = value >= 95 ? 'bad' : value >= warnAt ? 'warn' : 'ok';
  return (
    <div className="meter" role="meter" aria-label={label} aria-valuemin={0} aria-valuemax={100} aria-valuenow={Math.round(value)}>
      <div className={`meter-fill meter-${tone}`} style={{ width: `${value}%` }} />
    </div>
  );
}

export function Dl({ items }: { items: [ReactNode, ReactNode][] }) {
  return (
    <dl className="dl">
      {items
        .filter(([, v]) => v !== null && v !== undefined && v !== '')
        .map(([k, v], i) => (
          <div className="dl-row" key={i}>
            <dt>{k}</dt>
            <dd>{v}</dd>
          </div>
        ))}
    </dl>
  );
}
