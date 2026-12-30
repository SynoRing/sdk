#!/usr/bin/env node
// Decode '<channel> <hex>' lines from stdin to canonical JSON lines on stdout.
// See src/tools/dump.ts for the formats. Needs the built package (dist/).
import { runDump } from '../dist/tools/dump.js';

const chunks = [];
for await (const chunk of process.stdin) chunks.push(chunk);
const { code, stdout, stderr } = runDump(process.argv.slice(2), Buffer.concat(chunks).toString('utf8'));
if (stderr) process.stderr.write(stderr);
if (stdout) process.stdout.write(stdout);
process.exitCode = code;
