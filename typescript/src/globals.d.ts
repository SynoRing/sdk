// The host globals the SDK relies on besides the ECMAScript library. Browsers,
// Electron and Node.js all provide them. The sources are compiled against this
// file instead of the DOM or Node.js typings, so that nothing else from either
// platform can slip into the core.

declare function setTimeout(callback: () => void, ms?: number): number;
declare function clearTimeout(handle: number | undefined): void;
declare function setInterval(callback: () => void, ms?: number): number;
declare function clearInterval(handle: number | undefined): void;

declare const performance: { now(): number };

declare class TextEncoder {
  encode(input?: string): Uint8Array;
}

declare class TextDecoder {
  decode(input?: Uint8Array): string;
}
