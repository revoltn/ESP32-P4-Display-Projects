// The settings form, generated from the hub's JSON Schema (GET /api/v1/config/schema). Every
// control writes through onChange(path, value); the page owns the document and the save.

import { createContext, useContext, useId, useState, type ReactNode } from 'react';
import type { JsonSchema } from '../api/types';
import { classify, errorsUnder, labelFor, makeDefault, pathKey, patternHint, resolve, type FieldKind } from '../lib/schema';

type Path = (string | number)[];

export interface FormHints {
  /** Suggestions for a text field, by dotted path with `*` for any key or index. */
  suggestions?: Record<string, string[]>;
  /** Maps whose keys are managed elsewhere (no add or remove here), with the reason. */
  fixedKeys?: Record<string, string>;
}

interface FormCtx {
  root: JsonSchema;
  errors: Map<string, string[]>;
  onChange: (path: Path, value: unknown) => void;
  hints: FormHints;
}

const Ctx = createContext<FormCtx | null>(null);

function useForm(): FormCtx {
  const ctx = useContext(Ctx);
  if (!ctx) throw new Error('SchemaForm field outside SchemaForm');
  return ctx;
}

function hintKey(path: Path): string {
  return path.map((p) => (typeof p === 'number' ? '*' : p)).join('.');
}

function matchHint<T>(table: Record<string, T> | undefined, path: Path): T | undefined {
  if (!table) return undefined;
  const exact = table[pathKey(path)];
  if (exact !== undefined) return exact;
  const wild = hintKey(path);
  if (table[wild] !== undefined) return table[wild];
  // map keys: try replacing each segment with *
  for (const key of Object.keys(table)) {
    const parts = key.split('.');
    if (parts.length === path.length && parts.every((p, i) => p === '*' || p === String(path[i]))) return table[key];
  }
  return undefined;
}

export function fieldId(path: Path): string {
  return `cfg-${path.join('-')}`.replace(/[^A-Za-z0-9_-]/g, '_');
}

function Errors({ path }: { path: Path }) {
  const { errors } = useForm();
  const msgs = errors.get(pathKey(path));
  if (!msgs?.length) return null;
  return (
    <ul className="field-errors" id={`${fieldId(path)}-err`}>
      {msgs.map((m, i) => (
        <li key={i}>{m}</li>
      ))}
    </ul>
  );
}

function Help({ schema }: { schema: JsonSchema }) {
  const parts: string[] = [];
  if (schema.description) parts.push(schema.description);
  return parts.length ? <span className="field-help">{parts.join(' ')}</span> : null;
}

function invalid(path: Path, errors: Map<string, string[]>): boolean {
  return (errors.get(pathKey(path))?.length ?? 0) > 0;
}

/** One field, chosen by the kind of schema node. */
export function Field({ schema, path, value, label, depth = 0 }: { schema: JsonSchema; path: Path; value: unknown; label: string; depth?: number }) {
  const { root } = useForm();
  const kind = classify(schema, root);
  return <FieldFor kind={kind} path={path} value={value} label={label} depth={depth} described={resolve(schema, root)} />;
}

function FieldFor({ kind, path, value, label, depth, described }: { kind: FieldKind; path: Path; value: unknown; label: string; depth: number; described: JsonSchema }) {
  switch (kind.k) {
    case 'object':
      return <ObjectField schema={kind.schema} path={path} value={value} label={label} depth={depth} />;
    case 'map':
      return <MapField kind={kind} path={path} value={value} label={label} depth={depth} />;
    case 'objectList':
      return <ObjectListField kind={kind} path={path} value={value} label={label} depth={depth} />;
    case 'enumList':
      return <EnumListField kind={kind} path={path} value={value} label={label} />;
    case 'primitiveList':
      return <PrimitiveListField kind={kind} path={path} value={value} label={label} />;
    case 'nullable':
      return <NullableField kind={kind} path={path} value={value} label={label} depth={depth} described={described} />;
    case 'json':
      return <JsonField path={path} value={value} label={label} schema={described} />;
    default:
      return <PrimitiveField kind={kind} path={path} value={value} label={label} schema={described} />;
  }
}

function isComplex(kind: FieldKind): boolean {
  return kind.k === 'object' || kind.k === 'map' || kind.k === 'objectList' || kind.k === 'json' || (kind.k === 'nullable' && kind.inner.type === 'object');
}

/** An object's fields: simple ones first in a grid, then nested sections. */
export function ObjectFields({ schema, path, value, depth }: { schema: JsonSchema; path: Path; value: unknown; depth: number }) {
  const { root } = useForm();
  const s = resolve(schema, root);
  const obj = (value && typeof value === 'object' ? value : {}) as Record<string, unknown>;
  const entries = Object.entries(s.properties ?? {}).map(([key, prop]) => ({ key, prop, kind: classify(prop, root) }));
  const simple = entries.filter((e) => !isComplex(e.kind));
  const complex = entries.filter((e) => isComplex(e.kind));
  return (
    <>
      {simple.length > 0 && (
        <div className="field-grid">
          {simple.map(({ key, prop }) => (
            <Field key={key} schema={prop} path={[...path, key]} value={obj[key]} label={labelFor(key)} depth={depth + 1} />
          ))}
        </div>
      )}
      {complex.map(({ key, prop }) => (
        <Field key={key} schema={prop} path={[...path, key]} value={obj[key]} label={labelFor(key)} depth={depth + 1} />
      ))}
    </>
  );
}

function Section({ path, label, summary, depth, children, actions, open }: {
  path: Path;
  label: string;
  summary?: ReactNode;
  depth: number;
  children: ReactNode;
  actions?: ReactNode;
  open?: boolean;
}) {
  const { errors } = useForm();
  const problems = errorsUnder(errors, path);
  return (
    <details className={`section depth-${Math.min(depth, 3)}`} open={open || problems > 0 || undefined} data-path={pathKey(path)}>
      <summary>
        <span className="section-label">{label}</span>
        {summary && <span className="section-summary muted">{summary}</span>}
        {problems > 0 && <span className="badge badge-bad">{problems} to fix</span>}
      </summary>
      <div className="section-body">
        {children}
        {actions && <div className="section-actions">{actions}</div>}
      </div>
    </details>
  );
}

function ObjectField({ schema, path, value, label, depth }: { schema: JsonSchema; path: Path; value: unknown; label: string; depth: number }) {
  const { root } = useForm();
  const s = resolve(schema, root);
  return (
    <Section path={path} label={label} depth={depth}>
      {s.description && <p className="field-help">{s.description}</p>}
      <ObjectFields schema={s} path={path} value={value} depth={depth} />
      <Errors path={path} />
    </Section>
  );
}

function itemTitle(item: unknown, index: number): string {
  if (item && typeof item === 'object') {
    const o = item as Record<string, unknown>;
    for (const key of ['name', 'id', 'camera_id']) if (typeof o[key] === 'string' && o[key]) return String(o[key]);
  }
  return `Item ${index + 1}`;
}

function ObjectListField({ kind, path, value, label, depth }: { kind: Extract<FieldKind, { k: 'objectList' }>; path: Path; value: unknown; label: string; depth: number }) {
  const { root, onChange } = useForm();
  const list = Array.isArray(value) ? value : [];
  const add = () => onChange(path, [...list, makeDefault(kind.item, root)]);
  const remove = (i: number) => onChange(path, list.filter((_, j) => j !== i));
  const move = (i: number, by: number) => {
    const next = [...list];
    const [item] = next.splice(i, 1);
    next.splice(i + by, 0, item);
    onChange(path, next);
  };
  return (
    <Section path={path} label={label} summary={`${list.length}`} depth={depth} actions={<button type="button" className="btn btn-small" onClick={add}>Add</button>}>
      {kind.schema.description && <p className="field-help">{kind.schema.description}</p>}
      {list.length === 0 && <p className="muted small">None.</p>}
      {list.map((item, i) => (
        <Section
          key={i}
          path={[...path, i]}
          label={itemTitle(item, i)}
          depth={depth + 1}
          actions={
            <>
              <button type="button" className="btn btn-small" disabled={i === 0} onClick={() => move(i, -1)}>
                Move up
              </button>
              <button type="button" className="btn btn-small" disabled={i === list.length - 1} onClick={() => move(i, 1)}>
                Move down
              </button>
              <button type="button" className="btn btn-small btn-danger" onClick={() => remove(i)}>
                Remove
              </button>
            </>
          }
        >
          <ObjectFields schema={kind.item} path={[...path, i]} value={item} depth={depth + 1} />
          <Errors path={[...path, i]} />
        </Section>
      ))}
      <Errors path={path} />
    </Section>
  );
}

function MapField({ kind, path, value, label, depth }: { kind: Extract<FieldKind, { k: 'map' }>; path: Path; value: unknown; label: string; depth: number }) {
  const { root, onChange, hints } = useForm();
  const obj = (value && typeof value === 'object' ? value : {}) as Record<string, unknown>;
  const fixed = matchHint(hints.fixedKeys, path);
  const [newKey, setNewKey] = useState('');
  const [keyError, setKeyError] = useState<string | null>(null);
  const valueKind = classify(kind.value, root);
  const add = () => {
    const key = newKey.trim();
    if (!key) return setKeyError('Enter a name.');
    if (kind.keyPattern && !new RegExp(kind.keyPattern, 'u').test(key)) return setKeyError(patternHint(kind.keyPattern));
    if (key in obj) return setKeyError('That name is already there.');
    onChange([...path, key], makeDefault(kind.value, root));
    setNewKey('');
    setKeyError(null);
  };
  const keys = Object.keys(obj);
  const inline = !isComplex(valueKind);
  return (
    <Section path={path} label={label} summary={`${keys.length}`} depth={depth}>
      {kind.schema.description && <p className="field-help">{kind.schema.description}</p>}
      {fixed && <p className="field-help">{fixed}</p>}
      {keys.length === 0 && <p className="muted small">None.</p>}
      {keys.map((key) =>
        inline ? (
          <div className="map-row" key={key}>
            <Field schema={kind.value} path={[...path, key]} value={obj[key]} label={key} depth={depth + 1} />
            {!fixed && (
              <button type="button" className="btn btn-small btn-danger" onClick={() => onChange([...path, key], undefined)}>
                Remove
              </button>
            )}
          </div>
        ) : (
          <Section
            key={key}
            path={[...path, key]}
            label={key}
            summary={itemTitle(obj[key], 0) !== 'Item 1' ? itemTitle(obj[key], 0) : undefined}
            depth={depth + 1}
            actions={
              fixed ? undefined : (
                <button type="button" className="btn btn-small btn-danger" onClick={() => onChange([...path, key], undefined)}>
                  Remove
                </button>
              )
            }
          >
            <FieldFor kind={valueKind} path={[...path, key]} value={obj[key]} label={key} depth={depth + 1} described={resolve(kind.value, root)} />
          </Section>
        ),
      )}
      {!fixed && (
        <div className="map-add">
          <input
            aria-label={`New name for ${label}`}
            value={newKey}
            onChange={(e) => {
              setNewKey(e.target.value);
              setKeyError(null);
            }}
            placeholder="Name"
          />
          <button type="button" className="btn btn-small" onClick={add}>
            Add
          </button>
          {keyError && <span className="field-errors inline">{keyError}</span>}
        </div>
      )}
      <Errors path={path} />
    </Section>
  );
}

function EnumListField({ kind, path, value, label }: { kind: Extract<FieldKind, { k: 'enumList' }>; path: Path; value: unknown; label: string }) {
  const { onChange, errors } = useForm();
  const list = Array.isArray(value) ? value : [];
  const toggle = (opt: unknown) =>
    onChange(path, list.includes(opt) ? list.filter((v) => v !== opt) : kind.options.filter((o) => o === opt || list.includes(o)));
  return (
    <fieldset className={`field checks${invalid(path, errors) ? ' invalid' : ''}`}>
      <legend>{label}</legend>
      <div className="check-row">
        {kind.options.map((opt) => (
          <label key={String(opt)} className="check">
            <input type="checkbox" checked={list.includes(opt)} onChange={() => toggle(opt)} /> {String(opt)}
          </label>
        ))}
      </div>
      <Help schema={kind.schema} />
      <Errors path={path} />
    </fieldset>
  );
}

function PrimitiveListField({ kind, path, value, label }: { kind: Extract<FieldKind, { k: 'primitiveList' }>; path: Path; value: unknown; label: string }) {
  const { onChange, errors, hints } = useForm();
  const list = (Array.isArray(value) ? value : []) as unknown[];
  const numeric = kind.item.type === 'number' || kind.item.type === 'integer';
  const suggestions = matchHint(hints.suggestions, path);
  const listId = useId();
  const setAt = (i: number, raw: string) => {
    const next = [...list];
    next[i] = numeric ? (raw === '' ? NaN : Number(raw)) : raw;
    onChange(path, next);
  };
  return (
    <fieldset className={`field list${invalid(path, errors) ? ' invalid' : ''}`}>
      <legend>{label}</legend>
      {list.map((item, i) => (
        <div className="list-row" key={i}>
          <input
            id={fieldId([...path, i])}
            aria-label={`${label} ${i + 1}`}
            type={numeric ? 'number' : 'text'}
            value={item === undefined || (typeof item === 'number' && Number.isNaN(item)) ? '' : String(item)}
            list={suggestions ? listId : undefined}
            onChange={(e) => setAt(i, e.target.value)}
            aria-invalid={invalid([...path, i], errors) || undefined}
          />
          <button type="button" className="btn btn-small btn-danger" onClick={() => onChange(path, list.filter((_, j) => j !== i))}>
            Remove
          </button>
          <Errors path={[...path, i]} />
        </div>
      ))}
      {suggestions && (
        <datalist id={listId}>
          {suggestions.map((s) => (
            <option key={s} value={s} />
          ))}
        </datalist>
      )}
      <div>
        <button type="button" className="btn btn-small" onClick={() => onChange(path, [...list, numeric ? 0 : ''])}>
          Add
        </button>
      </div>
      <Help schema={kind.schema} />
      <Errors path={path} />
    </fieldset>
  );
}

function NullableField({ kind, path, value, label, depth, described }: {
  kind: Extract<FieldKind, { k: 'nullable' }>;
  path: Path;
  value: unknown;
  label: string;
  depth: number;
  described: JsonSchema;
}) {
  const { root, onChange } = useForm();
  const innerKind = classify(kind.inner, root);
  const merged = { ...kind.inner, description: described.description ?? kind.inner.description };
  if (innerKind.k === 'string' || innerKind.k === 'number') {
    // Empty means "not set" (null).
    return <PrimitiveField kind={innerKind} path={path} value={value} label={label} schema={merged} nullable />;
  }
  if (innerKind.k === 'object') {
    const set = value !== null && value !== undefined;
    return (
      <Section path={path} label={label} summary={set ? undefined : 'not set'} depth={depth}>
        <label className="check">
          <input type="checkbox" checked={set} onChange={(e) => onChange(path, e.target.checked ? makeDefault(kind.inner, root) : null)} /> Set
        </label>
        {set && <ObjectFields schema={kind.inner} path={path} value={value} depth={depth} />}
        <Errors path={path} />
      </Section>
    );
  }
  return <JsonField path={path} value={value} label={label} schema={described} />;
}

function PrimitiveField({ kind, path, value, label, schema, nullable = false }: {
  kind: FieldKind;
  path: Path;
  value: unknown;
  label: string;
  schema: JsonSchema;
  nullable?: boolean;
}) {
  const { onChange, errors, hints } = useForm();
  const id = fieldId(path);
  const bad = invalid(path, errors);
  const listId = useId();
  const describedBy = bad ? `${id}-err` : undefined;
  const placeholder = schema.default !== undefined && schema.default !== null && schema.default !== '' ? `Default: ${String(schema.default)}` : nullable ? 'Not set' : undefined;

  if (kind.k === 'boolean') {
    return (
      <div className={`field field-check${bad ? ' invalid' : ''}`}>
        <label className="check" htmlFor={id}>
          <input id={id} type="checkbox" checked={value === true} onChange={(e) => onChange(path, e.target.checked)} aria-describedby={describedBy} /> {label}
        </label>
        <Help schema={schema} />
        <Errors path={path} />
      </div>
    );
  }

  let control: ReactNode;
  if (kind.k === 'enum') {
    control = (
      <select id={id} value={value === undefined ? '' : String(value)} onChange={(e) => onChange(path, kind.options.find((o) => String(o) === e.target.value))} aria-invalid={bad || undefined} aria-describedby={describedBy}>
        {value === undefined && <option value="">Choose…</option>}
        {kind.options.map((o) => (
          <option key={String(o)} value={String(o)}>
            {String(o)}
          </option>
        ))}
      </select>
    );
  } else if (kind.k === 'const') {
    control = <input id={id} value={String(kind.schema.const)} readOnly aria-readonly />;
  } else if (kind.k === 'number') {
    control = <NumberInput id={id} value={value} integer={kind.integer} schema={schema} nullable={nullable} placeholder={placeholder} onValue={(v) => onChange(path, v)} invalid={bad} describedBy={describedBy} />;
  } else if (kind.k === 'stringOrList') {
    const text = Array.isArray(value) ? value.join(', ') : typeof value === 'string' ? value : '';
    control = (
      <input
        id={id}
        value={text}
        onChange={(e) => {
          const names = e.target.value.split(',').map((t) => t.trim());
          const clean = names.filter(Boolean);
          onChange(path, clean.length > 1 ? clean : (clean[0] ?? ''));
        }}
        aria-invalid={bad || undefined}
        aria-describedby={describedBy}
        placeholder="One name, or several separated by commas"
      />
    );
  } else {
    const suggestions = matchHint(hints.suggestions, path);
    control = (
      <>
        <input
          id={id}
          type="text"
          value={typeof value === 'string' ? value : value === null || value === undefined ? '' : String(value)}
          onChange={(e) => onChange(path, nullable && e.target.value === '' ? null : e.target.value)}
          maxLength={schema.maxLength}
          placeholder={placeholder}
          list={suggestions ? listId : undefined}
          spellCheck={false}
          aria-invalid={bad || undefined}
          aria-describedby={describedBy}
        />
        {suggestions && (
          <datalist id={listId}>
            {suggestions.map((s) => (
              <option key={s} value={s} />
            ))}
          </datalist>
        )}
      </>
    );
  }
  return (
    <div className={`field${bad ? ' invalid' : ''}`}>
      <label htmlFor={id}>{label}</label>
      {control}
      <Help schema={schema} />
      <Errors path={path} />
    </div>
  );
}

/** A number box that lets people type freely ("0.", "-") and reports a number, null or undefined. */
function NumberInput({ id, value, integer, schema, nullable, placeholder, onValue, invalid: bad, describedBy }: {
  id: string;
  value: unknown;
  integer: boolean;
  schema: JsonSchema;
  nullable: boolean;
  placeholder?: string;
  onValue: (v: unknown) => void;
  invalid: boolean;
  describedBy?: string;
}) {
  const shown = typeof value === 'number' && Number.isFinite(value) ? String(value) : '';
  const [text, setText] = useState(shown);
  const [seen, setSeen] = useState<unknown>(value);
  if (!Object.is(seen, value)) {
    // Follow outside changes (reload, discard, 412) in the same render, unless the text already
    // means that number ("1.50" stays as typed).
    setSeen(value);
    if (!(text.trim() !== '' && Number(text) === value)) setText(shown);
  }
  return (
    <input
      id={id}
      type="number"
      inputMode={integer ? 'numeric' : 'decimal'}
      step={integer ? 1 : 'any'}
      min={schema.minimum}
      max={schema.maximum}
      value={text}
      placeholder={placeholder}
      aria-invalid={bad || undefined}
      aria-describedby={describedBy}
      onChange={(e) => {
        const t = e.target.value;
        setText(t);
        if (t.trim() === '') onValue(nullable ? null : undefined);
        else onValue(Number(t));
      }}
    />
  );
}

function JsonField({ path, value, label, schema }: { path: Path; value: unknown; label: string; schema: JsonSchema }) {
  const { onChange, errors } = useForm();
  const id = fieldId(path);
  const shown = value === undefined ? '' : JSON.stringify(value, null, 2);
  const [text, setText] = useState(shown);
  const [seen, setSeen] = useState(shown);
  const [parseError, setParseError] = useState<string | null>(null);
  if (seen !== shown) {
    setSeen(shown);
    setText(shown);
    setParseError(null);
  }
  return (
    <div className={`field field-json${invalid(path, errors) || parseError ? ' invalid' : ''}`}>
      <label htmlFor={id}>{label} <span className="muted small">(JSON)</span></label>
      <textarea
        id={id}
        rows={Math.min(12, Math.max(3, text.split('\n').length))}
        value={text}
        spellCheck={false}
        onChange={(e) => setText(e.target.value)}
        onBlur={() => {
          if (text.trim() === '') {
            onChange(path, undefined);
            return;
          }
          try {
            onChange(path, JSON.parse(text));
            setParseError(null);
          } catch {
            setParseError('This is not valid JSON.');
          }
        }}
      />
      <Help schema={schema} />
      {parseError && <ul className="field-errors"><li>{parseError}</li></ul>}
      <Errors path={path} />
    </div>
  );
}

export function SchemaForm({ root, errors, onChange, hints = {}, children }: {
  root: JsonSchema;
  errors: Map<string, string[]>;
  onChange: (path: Path, value: unknown) => void;
  hints?: FormHints;
  children: ReactNode;
}) {
  return <Ctx.Provider value={{ root, errors, onChange, hints }}>{children}</Ctx.Provider>;
}
