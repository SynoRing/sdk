// Shared by the tests: file access relative to this directory and hex conversion.
import { readFileSync } from 'node:fs';

export const read = (relative: string): Buffer => readFileSync(new URL(relative, import.meta.url));
export const readText = (relative: string): string => read(relative).toString('utf8');
export const bytes = (hex: string): Uint8Array => new Uint8Array(Buffer.from(hex, 'hex'));
export const hex = (data: Uint8Array): string => Buffer.from(data).toString('hex');
