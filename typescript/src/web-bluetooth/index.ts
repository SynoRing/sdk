// The ring's GATT service over Web Bluetooth: Chrome and Edge on desktop and
// Android, and Electron's renderer.
//
// Discovery matches on the advertised SynoRing service UUID and nothing else.
// The advertised name is shown by the platform's device chooser but is never
// used to find or select a ring; to tell rings apart, connect and compare
// `info.serial` (see `SessionOptions.serial`).
//
// Web Bluetooth needs a secure context, and `requestDevice` must be called
// from a user gesture. The platform negotiates the ATT MTU and performs long
// reads by itself.
import { RingDisconnected, RingError, RingNotFound, Unsupported } from '../errors.js';
import { RING_UUIDS, SERVICE_UUID, SMP_UUIDS } from '../protocol.js';
import type { NotifyChannel, Packet, ReadChannel, SmpChannel, Transport } from '../transport.js';

// The parts of the Web Bluetooth API this transport uses, declared
// structurally so that the package needs neither DOM nor Web Bluetooth
// typings. The platform's own objects (BluetoothDevice and so on) satisfy
// them as they are.

export interface BluetoothCharacteristicLike {
  readonly uuid: string;
  readonly value?: DataView | null;
  readValue(): Promise<DataView>;
  writeValueWithResponse(value: ArrayBuffer): Promise<void>;
  /** Used for the firmware update service only. */
  writeValueWithoutResponse?(value: ArrayBuffer): Promise<void>;
  startNotifications(): Promise<unknown>;
  stopNotifications(): Promise<unknown>;
  addEventListener(type: string, listener: () => void): void;
  removeEventListener(type: string, listener: () => void): void;
}

export interface BluetoothServiceLike {
  getCharacteristics(): Promise<BluetoothCharacteristicLike[]>;
}

export interface BluetoothServerLike {
  connect(): Promise<BluetoothServerLike>;
  disconnect(): void;
  getPrimaryService(service: string): Promise<BluetoothServiceLike>;
}

export interface BluetoothDeviceLike {
  readonly id: string;
  readonly name?: string | null;
  readonly gatt?: BluetoothServerLike | null;
  addEventListener(type: string, listener: () => void): void;
}

export interface BluetoothLike {
  requestDevice(options: {
    filters: { services: string[] }[];
    optionalServices?: string[];
  }): Promise<BluetoothDeviceLike>;
  getDevices?(): Promise<BluetoothDeviceLike[]>;
}

function bluetooth(): BluetoothLike | undefined {
  return (globalThis as { navigator?: { bluetooth?: BluetoothLike } }).navigator?.bluetooth;
}

/** Whether this runtime offers Web Bluetooth at all. */
export function bluetoothAvailable(): boolean {
  return bluetooth() !== undefined;
}

/**
 * Ask the platform for a ring: any device advertising the SynoRing service
 * UUID. A browser opens its own device chooser. Must be called from a user
 * gesture (a click or key press).
 *
 * The request also asks for the ring's firmware update service, which a page
 * may only use when it was named here: a ring chosen through another request
 * can be used for everything except firmware updates.
 *
 * Rejects with RingNotFound when the chooser is dismissed or Web Bluetooth is
 * not available.
 */
export async function requestRing(): Promise<BluetoothDeviceLike> {
  const api = bluetooth();
  if (!api) throw new RingNotFound('Web Bluetooth is not available in this browser.');
  try {
    return await api.requestDevice({
      filters: [{ services: [SERVICE_UUID] }],
      optionalServices: [SERVICE_UUID, SMP_UUIDS.service],
    });
  } catch (error) {
    if ((error as { name?: unknown } | null)?.name === 'NotFoundError') throw new RingNotFound('No ring was selected.');
    throw error;
  }
}

/**
 * A ring this origin was already allowed to use, without asking again. Null
 * when it is not among them or the platform cannot say.
 */
export async function rememberedRing(deviceId: string): Promise<BluetoothDeviceLike | null> {
  const api = bluetooth();
  if (!api || typeof api.getDevices !== 'function') return null;
  const devices = await api.getDevices();
  return devices.find((device) => device.id === deviceId) ?? null;
}

const NOTIFY: Record<NotifyChannel, string> = {
  imu: RING_UUIDS.imu,
  status: RING_UUIDS.status,
  event: RING_UUIDS.event,
  touch: RING_UUIDS.touch,
};
const READ: Record<ReadChannel, string> = { info: RING_UUIDS.info, status: RING_UUIDS.status };
const VALUE_CHANGED = 'characteristicvaluechanged';

/**
 * Transport over one Web Bluetooth device.
 *
 *     const transport = await WebBluetoothTransport.request();   // device chooser
 *     const session = new RingSession(transport);
 *     await session.open();
 *
 * To reconnect to a device the user chose earlier, pass it to the constructor
 * (see `rememberedRing`).
 */
export class WebBluetoothTransport implements Transport {
  onPacket: ((packet: Packet) => void) | null = null;
  onDisconnect: (() => void) | null = null;

  /** The platform's device object, as it was passed in. */
  readonly device: BluetoothDeviceLike;
  readonly address: string;

  private readonly chars = new Map<string, BluetoothCharacteristicLike>();
  private readonly listeners = new Map<NotifyChannel, () => void>();
  private server: BluetoothServerLike | null = null;
  private up = false;
  private queue: Promise<unknown> = Promise.resolve();
  private smpShare: {
    char: BluetoothCharacteristicLike;
    listener: () => void;
    channels: Set<SmpChannel>;
    started: Promise<void>;
  } | null = null;

  /**
   * `device` is a BluetoothDevice the caller already holds. `address` is what
   * the transport reports as its address, for callers that know the device
   * by another identifier than `device.id`.
   */
  constructor(device: BluetoothDeviceLike, address: string = device.id) {
    this.device = device;
    this.address = address;
    device.addEventListener('gattserverdisconnected', () => this.lost());
  }

  /** Let the user choose a ring (see `requestRing`) and wrap it. */
  static async request(): Promise<WebBluetoothTransport> {
    return new WebBluetoothTransport(await requestRing());
  }

  async connect(): Promise<void> {
    const gatt = this.device.gatt;
    if (!gatt) throw new RingNotFound('This device does not offer a GATT server.');
    let found: BluetoothCharacteristicLike[];
    try {
      const server = await gatt.connect();
      this.server = server;
      const service = await server.getPrimaryService(SERVICE_UUID);
      found = await service.getCharacteristics();
    } catch (error) {
      gatt.disconnect();
      const label = this.device.name || this.device.id;
      const reason = error instanceof Error ? error.message : String(error);
      throw new RingNotFound(`Could not connect to the ring (${label}): ${reason}. Move it closer or wake it.`);
    }
    this.chars.clear();
    this.listeners.clear();
    this.queue = Promise.resolve();
    for (const char of found) this.chars.set(char.uuid.toLowerCase(), char);
    if (!this.chars.has(RING_UUIDS.info)) {
      gatt.disconnect();
      throw new RingError(
        `Device ${this.device.id} offers the SynoRing service but has no INFO characteristic; ` +
          'it is not a supported ring.',
      );
    }
    this.up = true;
  }

  async disconnect(): Promise<void> {
    // Clearing `up` first keeps our own hang-up from being reported as a lost link.
    this.up = false;
    this.smpShare?.char.removeEventListener(VALUE_CHANGED, this.smpShare.listener);
    this.smpShare = null;
    for (const [channel, listener] of this.listeners) {
      this.chars.get(NOTIFY[channel])?.removeEventListener(VALUE_CHANGED, listener);
    }
    this.listeners.clear();
    this.chars.clear();
    this.device.gatt?.disconnect();
  }

  read(channel: ReadChannel): Promise<Uint8Array> {
    return this.exclusive(async () => bytes(await this.char(READ[channel]).readValue()));
  }

  write(data: Uint8Array): Promise<void> {
    // The platform wants the bytes in a buffer of their own.
    const copy = new ArrayBuffer(data.byteLength);
    new Uint8Array(copy).set(data);
    return this.exclusive(() => this.char(RING_UUIDS.command).writeValueWithResponse(copy));
  }

  async subscribe(channel: NotifyChannel): Promise<void> {
    if (this.listeners.has(channel)) return;
    const char = this.char(NOTIFY[channel]);
    const listener = (): void => {
      const value = char.value;
      if (value) this.onPacket?.({ channel, data: bytes(value), arrivalMs: performance.now() });
    };
    this.listeners.set(channel, listener);
    char.addEventListener(VALUE_CHANGED, listener);
    try {
      await this.exclusive(() => char.startNotifications());
    } catch (error) {
      if (this.listeners.get(channel) === listener) this.listeners.delete(channel);
      char.removeEventListener(VALUE_CHANGED, listener);
      throw error;
    }
  }

  async unsubscribe(channel: NotifyChannel): Promise<void> {
    const listener = this.listeners.get(channel);
    if (!listener) return;
    this.listeners.delete(channel);
    const char = this.char(NOTIFY[channel]);
    char.removeEventListener(VALUE_CHANGED, listener);
    await this.exclusive(() => char.stopNotifications());
  }

  /**
   * Open the firmware update service. Web Bluetooth does not tell the ATT
   * MTU, so the channel leaves `maxWriteLength` out and the client measures.
   */
  async smp(): Promise<SmpChannel> {
    const server = this.up ? this.server : null;
    if (!server) throw new RingDisconnected('Ring is disconnected.');
    let found: BluetoothCharacteristicLike | undefined;
    try {
      const service = await server.getPrimaryService(SMP_UUIDS.service);
      found = (await service.getCharacteristics()).find((c) => c.uuid.toLowerCase() === SMP_UUIDS.characteristic);
    } catch (error) {
      if (!this.up) throw new RingDisconnected('Ring is disconnected.');
      const reason = error instanceof Error ? error.message : String(error);
      throw new Unsupported(
        `The firmware update service cannot be used (${reason}). The page may use it only for a ring ` +
          'chosen through requestRing() of this SDK: let the user choose the ring again.',
      );
    }
    const char = found;
    if (!char || typeof char.writeValueWithoutResponse !== 'function') {
      throw new Unsupported('This ring does not offer firmware updates over Bluetooth.');
    }
    // The characteristic notifies or it does not: all open channels share one subscription, which ends with
    // the last of them. Stopping it for one channel would leave the others without answers.
    let existing = this.smpShare;
    if (!existing || existing.char !== char) {
      const channels = new Set<SmpChannel>();
      const listener = (): void => {
        const value = char.value;
        if (!value) return;
        const data = bytes(value);
        for (const open of [...channels]) open.onData?.(data);
      };
      char.addEventListener(VALUE_CHANGED, listener);
      const started = this.exclusive(async () => {
        await char.startNotifications();
      });
      started.catch(() => {});
      existing = { char, listener, channels, started };
      this.smpShare = existing;
    }
    const shared = existing;
    const leave = async (): Promise<void> => {
      if (!shared.channels.delete(channel) || shared.channels.size > 0) return;
      if (this.smpShare === shared) this.smpShare = null;
      char.removeEventListener(VALUE_CHANGED, shared.listener);
      if (this.up) await this.exclusive(() => char.stopNotifications());
    };
    const channel: SmpChannel = {
      onData: null,
      write: (data) => {
        const copy = new ArrayBuffer(data.byteLength);
        new Uint8Array(copy).set(data);
        return this.exclusive(() => {
          if (!this.up) throw new RingDisconnected('Ring is disconnected.');
          return char.writeValueWithoutResponse!(copy);
        });
      },
      close: leave,
    };
    shared.channels.add(channel);
    try {
      await shared.started;
    } catch (error) {
      shared.channels.delete(channel);
      if (this.smpShare === shared) this.smpShare = null;
      char.removeEventListener(VALUE_CHANGED, shared.listener);
      throw error;
    }
    return channel;
  }

  // Some platforms refuse a GATT operation while another one is in progress,
  // so reads, writes and notification changes run one at a time.
  private exclusive<T>(operation: () => Promise<T>): Promise<T> {
    const run = this.queue.then(operation);
    this.queue = run.catch(() => {});
    return run;
  }

  private char(uuid: string): BluetoothCharacteristicLike {
    const char = this.up ? this.chars.get(uuid) : undefined;
    if (!char) throw new RingDisconnected('Ring is disconnected.');
    return char;
  }

  private lost(): void {
    if (!this.up) return;
    this.up = false;
    this.smpShare = null;
    this.listeners.clear();
    this.chars.clear();
    this.onDisconnect?.();
  }
}

// The platform reuses the buffer behind a characteristic's value, so each packet gets its own copy.
function bytes(view: DataView): Uint8Array {
  return new Uint8Array(view.buffer.slice(view.byteOffset, view.byteOffset + view.byteLength));
}
