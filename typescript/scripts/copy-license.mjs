// The license lives at the repository root; a packed tarball needs its own copy.
import { copyFileSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
copyFileSync(resolve(root, '..', 'LICENSE'), resolve(root, 'LICENSE'));
