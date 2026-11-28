// A small fetch wrapper typed against the contract: paths, methods, path and query parameters and
// JSON bodies come from src/api/generated/web-api.ts, so a route the hub renames or removes is a
// type error here. Same origin only; the proxy (Pangolin, or Vite in development) adds the login.

import type { paths } from './generated/web-api';
import type { ApiErrorBody } from './types';

export type Method = 'get' | 'post' | 'put' | 'patch' | 'delete';

/** Paths that define the given method. */
export type PathsWith<M extends Method> = {
  [P in keyof paths]-?: [NonNullable<paths[P][M]>] extends [never] ? never : P;
}[keyof paths];

type Op<P extends keyof paths, M extends Method> = NonNullable<paths[P][M]>;
type Params<P extends keyof paths, M extends Method> = Op<P, M> extends { parameters: infer X } ? X : never;

export type PathParams<P extends keyof paths, M extends Method> =
  Params<P, M> extends { path: infer X } ? X : undefined;
export type QueryParams<P extends keyof paths, M extends Method> =
  Params<P, M> extends { query?: infer X } ? ([X] extends [never] ? undefined : X) : undefined;
export type JsonBody<P extends keyof paths, M extends Method> =
  Op<P, M> extends { requestBody: { content: { 'application/json': infer B } } } ? B : unknown;
export type JsonResponse<P extends keyof paths, M extends Method> =
  Op<P, M> extends { responses: { 200: { content: { 'application/json': infer R } } } } ? R : unknown;

export interface RequestOptions<P extends keyof paths, M extends Method> {
  path?: PathParams<P, M>;
  query?: QueryParams<P, M>;
  body?: JsonBody<P, M>;
  headers?: Record<string, string>;
  signal?: AbortSignal;
}

export interface ApiResult<T> {
  data: T;
  status: number;
  headers: Headers;
}

/** Any failed call: an HTTP error from the hub, or no answer at all (status 0). */
export class ApiError extends Error {
  readonly status: number;
  readonly code: string;
  readonly detail: string;
  readonly body: ApiErrorBody | null;
  readonly headers: Headers | null;

  constructor(status: number, code: string, detail: string, body: ApiErrorBody | null = null, headers: Headers | null = null) {
    super(detail || code);
    this.name = 'ApiError';
    this.status = status;
    this.code = code;
    this.detail = detail;
    this.body = body;
    this.headers = headers;
  }
}

function encodeValue(value: unknown): string {
  return typeof value === 'string' ? value : String(value);
}

/** Fill `{name}` placeholders and add the query string. Arrays repeat the parameter. */
export function buildUrl(template: string, path?: Record<string, unknown>, query?: Record<string, unknown>): string {
  let url = template.replace(/\{([^}]+)\}/g, (_, name: string) => {
    const value = path?.[name];
    if (value === undefined || value === null) throw new Error(`missing path parameter ${name} for ${template}`);
    return encodeURIComponent(encodeValue(value));
  });
  if (query) {
    const qs = new URLSearchParams();
    for (const [key, value] of Object.entries(query)) {
      if (value === undefined || value === null || value === '') continue;
      if (Array.isArray(value)) {
        for (const item of value) qs.append(key, encodeValue(item));
      } else {
        qs.append(key, encodeValue(value));
      }
    }
    const text = qs.toString();
    if (text) url += `?${text}`;
  }
  return url;
}

/** A typed URL for <img>, <video> and download links. */
export function urlFor<P extends PathsWith<'get'>>(
  path: P,
  params: { path?: PathParams<P, 'get'>; query?: QueryParams<P, 'get'> } = {},
): string {
  return buildUrl(path, params.path as Record<string, unknown> | undefined, params.query as Record<string, unknown> | undefined);
}

function detailText(detail: unknown): string {
  if (typeof detail === 'string') return detail;
  if (Array.isArray(detail)) {
    // FastAPI's own shape: [{loc, msg}, ...]
    return detail
      .map((d) => (d && typeof d === 'object' && 'msg' in d ? String((d as { msg: unknown }).msg) : String(d)))
      .join('; ');
  }
  return '';
}

export async function errorFromResponse(res: Response): Promise<ApiError> {
  let body: ApiErrorBody | null = null;
  try {
    const text = await res.text();
    body = text ? (JSON.parse(text) as ApiErrorBody) : null;
  } catch {
    body = null;
  }
  const code = typeof body?.error === 'string' ? body.error : `http_${res.status}`;
  const detail = detailText(body?.detail) || res.statusText || code;
  return new ApiError(res.status, code, detail, body, res.headers);
}

/** The sign-in proxy answered instead of the hub: a redirect to its sign-in page, or that page itself (HTML, not JSON). */
export function looksLikeSignIn(res: Response): boolean {
  if (res.type === 'opaqueredirect' || (res.status >= 300 && res.status < 400 && res.status !== 304)) return true;
  return res.ok && (res.headers.get('content-type') ?? '').toLowerCase().startsWith('text/html');
}

export type FetchLike = (input: string, init?: RequestInit) => Promise<Response>;

let fetchImpl: FetchLike = (input, init) => fetch(input, init);

/** Tests swap the transport. */
export function setFetch(impl: FetchLike): void {
  fetchImpl = impl;
}

export async function request<M extends Method, P extends PathsWith<M>>(
  method: M,
  path: P,
  options: RequestOptions<P, M> = {},
): Promise<ApiResult<JsonResponse<P, M>>> {
  const url = buildUrl(path, options.path as Record<string, unknown> | undefined, options.query as Record<string, unknown> | undefined);
  const headers: Record<string, string> = { Accept: 'application/json', ...options.headers };
  // redirect: manual - the hub's API never redirects; a redirect comes from the sign-in proxy and means "sign in again"
  // (followed, it would end in a cross-site page that fails like a dead network and look "offline").
  const init: RequestInit = { method: method.toUpperCase(), headers, credentials: 'same-origin', redirect: 'manual', signal: options.signal };
  if (options.body !== undefined) {
    headers['Content-Type'] = 'application/json';
    init.body = JSON.stringify(options.body);
  }
  let res: Response;
  try {
    res = await fetchImpl(url, init);
  } catch (err) {
    if (err instanceof DOMException && err.name === 'AbortError') throw err;
    throw new ApiError(0, 'network', 'The hub cannot be reached.');
  }
  if (looksLikeSignIn(res)) throw new ApiError(401, 'signin_required', 'Your sign-in has run out. Sign in again.', null, res.headers);
  if (!res.ok) throw await errorFromResponse(res);
  let data: unknown = undefined;
  if (res.status !== 204) {
    const text = await res.text();
    if (text) {
      try {
        data = JSON.parse(text);
      } catch {
        data = text;
      }
    }
  }
  return { data: data as JsonResponse<P, M>, status: res.status, headers: res.headers };
}
