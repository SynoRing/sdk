// What the published package promises: entry points, one runtime dependency,
// and a core that runs without DOM or Node.js APIs.
import { readdirSync } from 'node:fs';

import { describe, expect, it } from 'vitest';

import { readText } from './helpers.js';

interface Manifest {
  name: string;
  version: string;
  license: string;
  type: string;
  sideEffects: boolean;
  exports: Record<string, string | { types: string; default: string }>;
  bin: Record<string, string>;
  files: string[];
  dependencies: Record<string, string>;
  publishConfig: { access: string };
}

const manifest = JSON.parse(readText('../package.json')) as Manifest;

function sources(directory: string): string[] {
  return readdirSync(new URL(`${directory}/`, import.meta.url), { withFileTypes: true }).flatMap((entry) =>
    entry.isDirectory() ? sources(`${directory}/${entry.name}`) : [`${directory}/${entry.name}`],
  );
}

describe('package manifest', () => {
  it('is a public, side-effect-free ES module package', () => {
    expect(manifest).toMatchObject({
      name: '@synolabs/ringsdk',
      version: '0.2.0',
      license: 'Apache-2.0',
      type: 'module',
      sideEffects: false,
      publishConfig: { access: 'public' },
    });
    expect(manifest.files).toEqual(expect.arrayContaining(['dist', 'README.md', 'LICENSE']));
  });

  it('depends on the protobuf runtime and nothing else', () => {
    expect(Object.keys(manifest.dependencies)).toEqual(['@bufbuild/protobuf']);
  });

  it('every entry point is built from a source file', () => {
    const files = new Set(sources('../src').map((path) => path.replace('../src/', '')));
    expect(Object.keys(manifest.exports)).toEqual(
      expect.arrayContaining(['.', './sim', './web-bluetooth', './codec', './firmware', './diagnostics', './dump', './proto']),
    );
    for (const [subpath, target] of Object.entries(manifest.exports)) {
      if (typeof target === 'string') continue;
      for (const [kind, extension] of [['default', '.js'], ['types', '.d.ts']] as const) {
        const built = target[kind];
        expect(built, subpath).toMatch(/^\.\/dist\//);
        expect(built.endsWith(extension), `${subpath} ${kind}`).toBe(true);
        expect(files.has(built.replace('./dist/', '').replace(extension, '.ts')), `${subpath}: ${built}`).toBe(true);
      }
    }
    for (const target of Object.values(manifest.bin)) expect(readText(`../${target}`)).toContain('#!/usr/bin/env node');
  });
});

describe('sources', () => {
  const files = sources('../src').filter((path) => path.endsWith('.ts'));

  it('only the Web Bluetooth transport touches the browser', () => {
    // `tsc -p tsconfig.json` is the real guard: it compiles src without DOM
    // or Node.js typings. This names the offending file when someone adds one.
    for (const path of files.filter((file) => !file.includes('/web-bluetooth/'))) {
      const code = readText(path);
      expect(code, path).not.toMatch(/\b(navigator|window|document|process|Buffer)\s*[.[(]|from 'node:/);
    }
  });

  it('relative imports name the built file, as Node.js resolution needs', () => {
    for (const path of files) {
      for (const match of readText(path).matchAll(/from '(\.[^']*)'/g)) {
        expect(match[1], `${path}: ${match[0]}`).toMatch(/\.js$/);
      }
    }
  });
});
