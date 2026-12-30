// Remove the build output, so files deleted from src do not linger in dist.
import { rmSync } from 'node:fs';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

rmSync(resolve(dirname(fileURLToPath(import.meta.url)), '..', 'dist'), { recursive: true, force: true });
