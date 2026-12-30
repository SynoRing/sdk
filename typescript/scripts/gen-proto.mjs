// Regenerate the checked-in protobuf bindings in src/gen.
//
// Source: ../proto/synoring.proto, the wire protocol shared by the firmware
// and every SDK in this repository.
//
//     node scripts/gen-proto.mjs [--check]
//
// Needs the dev dependencies (buf and protoc-gen-es). `--check` only verifies
// that the checked-in files match the schema, and fails when they do not.
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { dirname, join, relative, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const SCHEMA = resolve(ROOT, '..', 'proto', 'synoring.proto');
const DEST = join(ROOT, 'src', 'gen');
const FILES = ['meta.ts', 'synoring_pb.ts'];

/** Write every generated file into `dest`. */
function generate(dest) {
  const schema = readFileSync(SCHEMA);
  const buf = join(ROOT, 'node_modules', '@bufbuild', 'buf', 'bin', 'buf');
  if (!existsSync(buf)) throw new Error('buf is not installed; run `pnpm install` first');
  const run = spawnSync(
    process.execPath,
    [
      buf,
      'generate',
      relative(ROOT, dirname(SCHEMA)),
      '--path',
      relative(ROOT, SCHEMA),
      '--template',
      'buf.gen.yaml',
      '--output',
      relative(ROOT, dest),
    ],
    { cwd: ROOT, stdio: 'inherit' },
  );
  if (run.status !== 0) throw new Error(`buf generate failed with status ${run.status}`);
  // The checked-in files use LF on every platform.
  const bindings = join(dest, 'synoring_pb.ts');
  writeFileSync(bindings, readFileSync(bindings, 'utf8').replace(/\r\n/g, '\n'));
  const version = /\bPROTO_VERSION\s*=\s*(\d+)/.exec(schema.toString('utf8'));
  if (!version) throw new Error('PROTO_VERSION not found in synoring.proto');
  writeFileSync(
    join(dest, 'meta.ts'),
    '// Schema provenance. Do not edit; run scripts/gen-proto.mjs.\n\n' +
      '/** Protocol version of the schema the bindings were generated from, as sent on the wire. */\n' +
      `export const PROTO_VERSION = ${Number(version[1])};\n` +
      '/** SHA-256 of proto/synoring.proto when the bindings were generated. */\n' +
      `export const SCHEMA_SHA256 = '${createHash('sha256').update(schema).digest('hex')}';\n`,
  );
}

if (!process.argv.includes('--check')) {
  mkdirSync(DEST, { recursive: true });
  generate(DEST);
  console.log(`Generated ${relative(ROOT, DEST)}`);
} else {
  // Inside the package, so buf sees a path below its working directory.
  const tmp = mkdtempSync(join(ROOT, 'node_modules', '.gen-check-'));
  let stale;
  try {
    generate(tmp);
    stale = FILES.filter(
      (name) => !existsSync(join(DEST, name)) || !readFileSync(join(DEST, name)).equals(readFileSync(join(tmp, name))),
    );
  } finally {
    rmSync(tmp, { recursive: true, force: true });
  }
  if (stale.length) {
    console.error(`Stale generated files: ${stale.join(', ')}; run \`pnpm gen\``);
    process.exit(1);
  }
  console.log('Generated bindings are up to date');
}
