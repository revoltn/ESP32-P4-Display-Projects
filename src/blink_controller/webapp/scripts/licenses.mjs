#!/usr/bin/env node
// List the runtime dependencies (what ends up in dist/) with their licences, and fail when one is
// not MIT, BSD, ISC or Apache-2.0 (the repository is public under MIT).
//
//   node scripts/licenses.mjs

import { execSync } from 'node:child_process';
import { readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const webapp = join(dirname(fileURLToPath(import.meta.url)), '..');
const ALLOWED = /^(MIT|ISC|Apache-2\.0|BSD-2-Clause|BSD-3-Clause|0BSD)$/;

// A fixed command line, no user input: run it through the shell so npm.cmd works on Windows.
const tree = JSON.parse(execSync('npm ls --omit=dev --all --json', { cwd: webapp, encoding: 'utf8' }));

const seen = new Map();
function walk(deps) {
  for (const [name, info] of Object.entries(deps ?? {})) {
    const key = `${name}@${info.version}`;
    if (!seen.has(key)) {
      const pkg = JSON.parse(readFileSync(join(webapp, 'node_modules', name, 'package.json'), 'utf8'));
      seen.set(key, typeof pkg.license === 'string' ? pkg.license : (pkg.license?.type ?? 'UNKNOWN'));
    }
    // A "deduped" entry has no children listed; the full one does. Walk every listing.
    walk(info.dependencies);
  }
}
walk(tree.dependencies);

let bad = 0;
for (const [key, license] of [...seen].sort()) {
  const ok = ALLOWED.test(license);
  if (!ok) bad++;
  console.log(`${ok ? '  ' : '!!'} ${key.padEnd(32)} ${license}`);
}
if (bad) {
  console.error(`${bad} runtime package(s) with a licence outside MIT/BSD/ISC/Apache-2.0`);
  process.exit(1);
}
