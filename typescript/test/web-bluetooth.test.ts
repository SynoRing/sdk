// The Web Bluetooth transport against a stand-in for the platform's
// BluetoothDevice whose GATT server is a simulated ring. No radio is involved.
import { afterEach, describe, expect, it, vi } from 'vitest';

import { RING_UUIDS, RingDisconnected, RingError, RingNotFound, RingSession, SERVICE_UUID, SMP_UUIDS } from '../src/index.js';
import type { ImuBatch, NotifyChannel, Packet, ReadChannel } from '../src/index.js';
import { SimulatedRing } from '../src/sim/simulated-ring.js';
import {
  WebBluetoothTransport,
  bluetoothAvailable,
  rememberedRing,
  requestRing,
  type BluetoothCharacteristicLike,
  type BluetoothDeviceLike,
  type BluetoothLike,
  type BluetoothServerLike,
} from '../src/web-bluetooth/index.js';

// The platform's own types satisfy the structural ones the transport asks
// for: this compiles only while that holds.
export const acceptsPlatformDevice = (device: BluetoothDevice): BluetoothDeviceLike => device;
export const acceptsPlatformApi = (api: Bluetooth): BluetoothLike => api;
export const wrapsPlatformDevice = (device: BluetoothDevice): WebBluetoothTransport => new WebBluetoothTransport(device);

const CHANNEL = new Map<string, NotifyChannel | ReadChannel | 'command'>(
  (['imu', 'status', 'command', 'event', 'touch', 'info'] as const).map((name) => [RING_UUIDS[name], name]),
);

const view = (data: Uint8Array): DataView => new DataView(data.buffer, data.byteOffset, data.byteLength);

/** One characteristic of the fake GATT server. Like a real one it refuses overlapping operations. */
class FakeCharacteristic implements BluetoothCharacteristicLike {
  value: DataView | null = null;
  readonly listeners = new Set<() => void>();

  constructor(
    readonly uuid: string,
    private readonly device: FakeDevice,
  ) {}

  private get channel(): NotifyChannel | ReadChannel | 'command' {
    return CHANNEL.get(this.uuid.toLowerCase())!;
  }

  private async operation<T>(run: () => Promise<T>): Promise<T> {
    if (!this.device.connected) throw new Error('GATT Server is disconnected.');
    if (this.device.busy) throw new Error('GATT operation already in progress.');
    this.device.busy = true;
    this.device.operations.push(this.channel);
    try {
      await new Promise((resolve) => setTimeout(resolve, 1));
      return await run();
    } finally {
      this.device.busy = false;
    }
  }

  readValue(): Promise<DataView> {
    return this.operation(async () => view(await this.device.ring.read(this.channel as ReadChannel)));
  }

  writeValueWithResponse(value: ArrayBuffer): Promise<void> {
    return this.operation(() => this.device.ring.write(new Uint8Array(value)));
  }

  startNotifications(): Promise<unknown> {
    return this.operation(() => this.device.ring.subscribe(this.channel as NotifyChannel));
  }

  stopNotifications(): Promise<unknown> {
    return this.operation(() => this.device.ring.unsubscribe(this.channel as NotifyChannel));
  }

  addEventListener(type: string, listener: () => void): void {
    if (type === 'characteristicvaluechanged') this.listeners.add(listener);
  }

  removeEventListener(_type: string, listener: () => void): void {
    this.listeners.delete(listener);
  }
}

class FakeDevice implements BluetoothDeviceLike {
  readonly id = 'device-id-1';
  readonly ring: SimulatedRing;
  readonly operations: string[] = [];
  connected = false;
  busy = false;
  connects = 0;
  /** UUIDs the service offers; tests remove some. */
  uuids: string[] = [...CHANNEL.keys()].map((uuid) => uuid.toUpperCase());
  requestedService: string | null = null;
  private chars = new Map<NotifyChannel | ReadChannel | 'command', FakeCharacteristic>();
  private readonly lost = new Set<() => void>();
  // One buffer for all notifications of a channel, as platforms do.
  private readonly shared = new Uint8Array(512);

  readonly gatt: BluetoothServerLike = {
    connect: async () => {
      await this.ring.connect();
      this.connects += 1;
      this.connected = true;
      return this.gatt;
    },
    disconnect: () => {
      if (!this.connected) return;
      this.connected = false;
      void this.ring.disconnect();
    },
    getPrimaryService: async (service) => {
      this.requestedService = service;
      return {
        getCharacteristics: async () => {
          this.chars = new Map(
            this.uuids.map((uuid) => [CHANNEL.get(uuid.toLowerCase())!, new FakeCharacteristic(uuid, this)]),
          );
          return [...this.chars.values()];
        },
      };
    },
  };

  constructor(ring: SimulatedRing = new SimulatedRing()) {
    this.ring = ring;
    ring.onPacket = (packet: Packet) => {
      const char = this.chars.get(packet.channel);
      if (!char) return;
      this.shared.set(packet.data);
      char.value = view(this.shared.subarray(0, packet.data.length));
      for (const listener of [...char.listeners]) listener();
    };
    ring.onDisconnect = () => {
      this.connected = false;
      for (const listener of [...this.lost]) listener();
    };
  }

  get name(): string {
    return this.ring.name;
  }

  addEventListener(type: string, listener: () => void): void {
    if (type === 'gattserverdisconnected') this.lost.add(listener);
  }
}

const sessions: RingSession[] = [];

afterEach(async () => {
  vi.unstubAllGlobals();
  for (const session of sessions.splice(0)) await session.close();
});

function session(transport: WebBluetoothTransport): RingSession {
  const made = new RingSession(transport, {
    reconnect: { initialBackoffMs: 5, maxBackoffMs: 20, maxAttempts: null },
    clockSync: false,
  });
  sessions.push(made);
  return made;
}

async function waitFor(check: () => boolean, what: string, timeoutMs = 2000): Promise<void> {
  const start = Date.now();
  while (!check()) {
    if (Date.now() - start > timeoutMs) throw new Error(`Timed out waiting for ${what}`);
    await new Promise((resolve) => setTimeout(resolve, 2));
  }
}

describe('finding a ring', () => {
  it('is not available without navigator.bluetooth', async () => {
    vi.stubGlobal('navigator', {});
    expect(bluetoothAvailable()).toBe(false);
    await expect(requestRing()).rejects.toBeInstanceOf(RingNotFound);
    expect(await rememberedRing('device-id-1')).toBeNull();
    await expect(WebBluetoothTransport.request()).rejects.toBeInstanceOf(RingNotFound);
  });

  it('asks for the service UUID and never for a name', async () => {
    const device = new FakeDevice();
    const requestDevice = vi.fn<BluetoothLike['requestDevice']>(async () => device);
    vi.stubGlobal('navigator', { bluetooth: { requestDevice } });
    expect(bluetoothAvailable()).toBe(true);
    expect(await requestRing()).toBe(device);
    expect(requestDevice).toHaveBeenCalledExactlyOnceWith({
      filters: [{ services: [SERVICE_UUID] }],
      optionalServices: [SERVICE_UUID, SMP_UUIDS.service],
    });
    const transport = await WebBluetoothTransport.request();
    expect(transport.device).toBe(device);
    expect(transport.address).toBe('device-id-1');
  });

  it('a dismissed chooser is reported as no ring found; other failures pass through', async () => {
    const dismissed = Object.assign(new Error('User cancelled the requestDevice() chooser.'), { name: 'NotFoundError' });
    const denied = Object.assign(new Error('Must be handling a user gesture.'), { name: 'SecurityError' });
    const requestDevice = vi.fn<BluetoothLike['requestDevice']>();
    vi.stubGlobal('navigator', { bluetooth: { requestDevice } });
    requestDevice.mockRejectedValueOnce(dismissed);
    await expect(requestRing()).rejects.toBeInstanceOf(RingNotFound);
    requestDevice.mockRejectedValueOnce(denied);
    await expect(requestRing()).rejects.toBe(denied);
  });

  it('finds a ring the origin was already allowed to use by its id', async () => {
    const device = new FakeDevice();
    vi.stubGlobal('navigator', { bluetooth: { requestDevice: vi.fn(), getDevices: async () => [device] } });
    expect(await rememberedRing('device-id-1')).toBe(device);
    expect(await rememberedRing('another')).toBeNull();
    // A platform without getDevices cannot say.
    vi.stubGlobal('navigator', { bluetooth: { requestDevice: vi.fn() } });
    expect(await rememberedRing('device-id-1')).toBeNull();
  });
});

describe('transport', () => {
  it('carries a whole session: handshake, commands, a stream, touch, close', async () => {
    const device = new FakeDevice(new SimulatedRing({ serial: 'WB0001', batteryPct: 81 }));
    const ring = session(new WebBluetoothTransport(device));
    const batches: ImuBatch[] = [];
    ring.on('imu', (batch) => batches.push(batch));
    await ring.open();
    expect(device.requestedService).toBe(SERVICE_UUID);
    expect(ring.info).toMatchObject({ serial: 'WB0001', address: 'device-id-1', protocol: '0.1.1' });
    expect(ring.status?.battery.percent).toBe(81);
    // INFO, then STATUS, then the two notifications every session needs.
    expect(device.operations).toEqual(['info', 'status', 'event', 'status']);

    await ring.setName('Over the air');
    expect(device.ring.name).toBe('Over the air');
    await ring.startImuStream('realtime', { orientation: true });
    await waitFor(() => batches.length >= 2, 'two IMU batches');
    expect(batches[0]!.samples[0]!.orientation!.toArray()).toEqual([1, 0, 0, 0]);
    await ring.stopImuStream();

    let touched = false;
    ring.on('touch', (frame) => (touched ||= frame.active));
    await ring.enableNotifications('touch');
    device.ring.emitTouch(0.5);
    expect(touched).toBe(true);

    await ring.close();
    expect(device.connected).toBe(false);
  });

  it('reports the address it was given when the caller knows the device by another one', () => {
    const transport = new WebBluetoothTransport(new FakeDevice(), 'AA:BB:CC:DD:EE:FF');
    expect(transport.address).toBe('AA:BB:CC:DD:EE:FF');
  });

  it('runs GATT operations one at a time', async () => {
    const device = new FakeDevice();
    const transport = new WebBluetoothTransport(device);
    await transport.connect();
    const results = await Promise.all([
      transport.read('info'),
      transport.subscribe('event'),
      transport.read('status'),
      transport.subscribe('touch'),
      transport.read('info'),
    ]);
    expect(results[0]).toBeInstanceOf(Uint8Array);
    expect(device.operations).toEqual(['info', 'event', 'status', 'touch', 'info']);
    // A failed operation does not block the ones behind it.
    device.ring.write = async () => {
      throw new Error('write failed');
    };
    const failed = transport.write(new Uint8Array([1])).catch((e: unknown) => e);
    const after = transport.read('status');
    expect(await failed).toBeInstanceOf(Error);
    expect(await after).toBeInstanceOf(Uint8Array);
    await transport.disconnect();
  });

  it('hands out its own copy of every packet', async () => {
    const device = new FakeDevice();
    const transport = new WebBluetoothTransport(device);
    const packets: Packet[] = [];
    transport.onPacket = (packet) => packets.push(packet);
    await transport.connect();
    await transport.subscribe('touch');
    await transport.subscribe('touch'); // Subscribing twice adds no second listener.
    device.ring.emitTouch(0.2);
    device.ring.emitTouch(null);
    expect(packets).toHaveLength(2);
    expect(packets[0]!.channel).toBe('touch');
    expect(packets[0]!.data.buffer).not.toBe(packets[1]!.data.buffer);
    expect(packets[0]!.data.byteOffset).toBe(0);
    expect([...packets[0]!.data]).not.toEqual([...packets[1]!.data]);
    expect(Math.abs(packets[0]!.arrivalMs - performance.now())).toBeLessThan(1000);
    await transport.unsubscribe('touch');
    device.ring.emitTouch(0.4);
    expect(packets).toHaveLength(2);
    await transport.unsubscribe('touch'); // Not subscribed: nothing to do.
    await transport.disconnect();
  });

  it('refuses a device that has the service but no INFO characteristic', async () => {
    const device = new FakeDevice();
    device.uuids = device.uuids.filter((uuid) => uuid.toLowerCase() !== RING_UUIDS.info);
    const error = await new WebBluetoothTransport(device).connect().catch((e: unknown) => e);
    expect(error).toBeInstanceOf(RingError);
    expect(error).not.toBeInstanceOf(RingNotFound);
    expect((error as Error).message).toContain('no INFO characteristic');
    expect(device.connected).toBe(false);
  });

  it('reports a ring that cannot be reached, with the reason', async () => {
    const device = new FakeDevice();
    device.ring.unreachable = true;
    const error = await new WebBluetoothTransport(device).connect().catch((e: unknown) => e);
    expect(error).toBeInstanceOf(RingNotFound);
    expect((error as Error).message).toContain('Could not connect to the ring');
    const noGatt: BluetoothDeviceLike = { id: 'x', gatt: null, addEventListener: () => {} };
    await expect(new WebBluetoothTransport(noGatt).connect()).rejects.toBeInstanceOf(RingNotFound);
  });

  it('refuses to read or write while not connected', async () => {
    const transport = new WebBluetoothTransport(new FakeDevice());
    await expect(transport.read('info')).rejects.toBeInstanceOf(RingDisconnected);
    await expect(transport.write(new Uint8Array([1]))).rejects.toBeInstanceOf(RingDisconnected);
    await expect(transport.subscribe('imu')).rejects.toBeInstanceOf(RingDisconnected);
  });

  it('tells a lost link from its own hang-up, and the session reconnects after a loss', async () => {
    const device = new FakeDevice();
    const transport = new WebBluetoothTransport(device);
    const ring = session(transport);
    const events: string[] = [];
    ring.on('connection', (e) => events.push(e.type === 'disconnected' ? `disconnected:${e.reason}` : e.type));
    await ring.open();
    await ring.enableNotifications('touch');
    device.ring.dropLink();
    await waitFor(() => events.at(-1) === 'connected' && events.length > 1, 'reconnection');
    expect(events).toEqual(['connected', 'disconnected:LINK_LOST', 'reconnecting', 'connected']);
    expect(device.connects).toBe(2);
    // Notifications are back on the new connection's characteristics.
    let frames = 0;
    ring.on('touch', () => (frames += 1));
    device.ring.emitTouch(0.5);
    expect(frames).toBe(1);
    await ring.close();
    expect(events.at(-1)).toBe('disconnected:CLOSED');
    expect(events.filter((e) => e === 'disconnected:LINK_LOST')).toHaveLength(1);
  });
});
