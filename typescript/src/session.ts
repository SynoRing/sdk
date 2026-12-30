// One ring, one session: handshake, commands with acknowledgement, status,
// clock calibration and reconnection.
import { DeviceClock } from './clock.js';
import { decodeEvent, decodeImu, decodeInfo, decodeStatus, decodeTouch, encodeCommand } from './codec.js';
import {
  ProtocolMismatch,
  RingBusy,
  RingCommandError,
  RingDisconnected,
  RingError,
  RingIdentityChanged,
  RingTimeoutError,
  Unsupported,
} from './errors.js';
import { checkProtocolVersion } from './protocol.js';
import type { NotifyChannel, Packet, Transport } from './transport.js';
import {
  AckStatus,
  DEFAULT_IMU_CONFIG,
  DEFAULT_RECONNECT,
  PowerAction,
  StreamProfile,
  TOUCH_ELECTRODES,
  type ClockProbe,
  type ClockSync,
  type CommandBody,
  type ConnectionEvent,
  type CustomProfile,
  type DeviceInfo,
  type DeviceStatus,
  type ImuBatch,
  type ImuConfig,
  type LinkParams,
  type LogMessage,
  type PowerPolicy,
  type ReconnectPolicy,
  type RingEvent,
  type TouchConfig,
  type TouchFrame,
} from './types.js';

export interface SessionEvents {
  connection: ConnectionEvent;
  status: DeviceStatus;
  imu: ImuBatch;
  touch: TouchFrame;
  log: LogMessage;
  /** A clock calibration completed (automatic or requested). */
  clockSync: ClockSync;
}

export interface SessionOptions {
  /** Null disables automatic reconnection. */
  reconnect?: ReconnectPolicy | null;
  /** Receives problems that are survivable, such as an undecodable packet. */
  onWarning?: (message: string) => void;
  /**
   * The serial number the ring must report. `open()` rejects with
   * RingIdentityChanged when another ring answers. A reconnect always
   * requires the serial of the ring the session was opened with.
   */
  serial?: string;
  /**
   * Calibrate the device-to-host clock mapping automatically: after every
   * (re)connection and then whenever the calibration is older than 30 s.
   * It runs in the background and never delays `open()`. Default true; with
   * false, timestamps are mapped from notification arrival times alone until
   * `syncClock()` is called.
   */
  clockSync?: boolean;
}

type ReplyKind = 'ack' | 'timeReply' | 'profileApplied';
type ReplyEvent = Extract<RingEvent, { reqId: number }>;
type Reply = { event: ReplyEvent; arrivalMs: number };
type CommandResult = { event: ReplyEvent; sentMs: number; arrivalMs: number } | null;

interface Deferred<T> {
  promise: Promise<T>;
  resolve(value: T): void;
  reject(error: unknown): void;
}

function deferred<T>(): Deferred<T> {
  let resolve!: (value: T) => void;
  let reject!: (error: unknown) => void;
  const promise = new Promise<T>((res, rej) => {
    resolve = res;
    reject = rej;
  });
  // A waiter may be failed before anyone awaits it; that must not surface as an unhandled rejection.
  promise.catch(() => {});
  return { promise, resolve, reject };
}

const sleep = (ms: number): Promise<void> => new Promise((resolve) => setTimeout(resolve, ms));

function withTimeout<T>(promise: Promise<T>, ms: number, onTimeout: () => Error): Promise<T> {
  return new Promise<T>((resolve, reject) => {
    const timer = setTimeout(() => reject(onTimeout()), Math.max(1, ms));
    promise.then(
      (value) => {
        clearTimeout(timer);
        resolve(value);
      },
      (error: unknown) => {
        clearTimeout(timer);
        reject(error);
      },
    );
  });
}

const message = (error: unknown): string => (error instanceof Error ? error.message : String(error));

const PROFILE_NAMES = {
  idle: StreamProfile.IDLE,
  realtime: StreamProfile.REALTIME,
  record: StreamProfile.RECORD,
} as const;
export type NamedProfile = keyof typeof PROFILE_NAMES;

// Rejects control characters and separators other than a plain space.
const NOT_PRINTABLE = /[\p{C}\p{Zl}\p{Zp}]|[^\S ]/u;

const NO_ORIENTATION =
  "This ring's firmware does not provide orientation output (info.capabilities.orientation is false).";
/** First protocol version (wire value of 0.1.1) with per-electrode touch tuning. */
const ELECTRODE_TUNING_PROTO = 101;
/** Round trips of one clock calibration. */
const CLOCK_PROBES = 8;
/** How often the automatic calibration looks at its age, and the age it renews at. */
const CLOCK_RENEW_MS = 30_000;

function requireConfirm(options: { confirm: true } | undefined, action: string, consequence: string): void {
  if (options?.confirm !== true) throw new RingError(`${action} requires { confirm: true }: ${consequence}`);
}

/**
 * One device session over a Transport.
 *
 *     const session = new RingSession(transport);
 *     session.on('imu', (batch) => { ... });
 *     await session.open();
 *     await session.startImuStream('realtime', { orientation: true });
 */
export class RingSession {
  /** Static identity, set by the handshake. */
  info: DeviceInfo | null = null;
  /** The latest status: read at the handshake, then kept current by notifications and commands. */
  status: DeviceStatus | null = null;
  /** Packets that could not be decoded since the session opened. */
  decodeErrors = 0;
  /** Device-to-host clock mapping; `clock.snapshot()` shows its state. */
  readonly clock = new DeviceClock();
  readonly transport: Transport;

  private readonly listeners = new Map<keyof SessionEvents, Set<(value: never) => void>>();
  private readonly pending = new Map<string, Deferred<Reply>>();
  private readonly wanted = new Set<NotifyChannel>();
  private reconnect: ReconnectPolicy | null;
  private readonly onWarning: (message: string) => void;
  private readonly expectedSerial: string | undefined;
  private readonly autoClock: boolean;
  private reqId = 0;
  private ready = false;
  private opened = false;
  private closing = false;
  private reconnecting = false;
  private generation = 0;
  private disconnectReason: string | null = null;
  private forceBoundary = false;
  private stream: { profile: 'realtime' | 'record'; config: Required<ImuConfig>; active: boolean } | null = null;
  private profileLock: Promise<unknown> = Promise.resolve();
  private clockRun: Promise<ClockSync> | null = null;
  private clockTimer: ReturnType<typeof setInterval> | null = null;

  constructor(transport: Transport, options: SessionOptions = {}) {
    this.transport = transport;
    this.reconnect = options.reconnect === undefined ? DEFAULT_RECONNECT : options.reconnect;
    this.onWarning = options.onWarning ?? (() => {});
    this.expectedSerial = options.serial;
    this.autoClock = options.clockSync ?? true;
  }

  /** Whether the handshake is complete and commands can be sent. */
  get isConnected(): boolean {
    return this.ready;
  }

  /** Whether the session reconnects by itself after the link is lost (the `reconnect` option). */
  get reconnects(): boolean {
    return this.reconnect !== null;
  }

  /** Subscribe to decoded data. Returns the function that removes the listener. */
  on<K extends keyof SessionEvents>(name: K, listener: (value: SessionEvents[K]) => void): () => void {
    let set = this.listeners.get(name);
    if (!set) this.listeners.set(name, (set = new Set()));
    set.add(listener as (value: never) => void);
    return () => set.delete(listener as (value: never) => void);
  }

  private emit<K extends keyof SessionEvents>(name: K, value: SessionEvents[K]): void {
    for (const listener of [...(this.listeners.get(name) ?? [])]) {
      try {
        (listener as (value: SessionEvents[K]) => void)(value);
      } catch (error) {
        this.onWarning(`${name} listener failed: ${String(error)}`);
      }
    }
  }

  /** Connect and complete the handshake. On failure the link is released. */
  async open(): Promise<void> {
    if (this.opened) throw new RingError('Session was already opened; create a new one.');
    this.opened = true;
    this.transport.onPacket = (packet) => this.handlePacket(packet);
    this.transport.onDisconnect = () => this.handleLost();
    try {
      await this.handshake(this.expectedSerial);
    } catch (error) {
      await this.close();
      throw error;
    }
    this.emit('connection', { type: 'connected', serial: this.info!.serial });
    if (this.autoClock) {
      void this.ensureClock(true);
      this.clockTimer = setInterval(() => void this.ensureClock(false), CLOCK_RENEW_MS);
    }
  }

  /** Stop streaming, fail waiting commands and release the link. */
  async close(): Promise<void> {
    if (this.closing) return;
    if (this.clockTimer !== null) clearInterval(this.clockTimer);
    this.clockTimer = null;
    if (this.stream && this.ready) {
      try {
        await this.stopImuStream();
      } catch {
        // Best effort: the link may already be gone.
      }
    }
    this.closing = true;
    const wasReady = this.ready;
    this.ready = false;
    this.failPending(new RingDisconnected('Ring session closed.'));
    try {
      await this.transport.disconnect();
    } finally {
      this.transport.onPacket = null;
      this.transport.onDisconnect = null;
    }
    if (wasReady) this.emit('connection', { type: 'disconnected', reason: 'CLOSED' });
  }

  // INFO, version check, STATUS, then notifications.
  private async handshake(expectedSerial?: string): Promise<void> {
    await this.transport.connect();
    const info = decodeInfo(await this.transport.read('info'), this.transport.address);
    checkProtocolVersion(info.protoVersion);
    if (expectedSerial !== undefined && info.serial !== expectedSerial) {
      throw new RingIdentityChanged(`Expected serial ${expectedSerial}, got ${info.serial}.`);
    }
    this.info = info;
    this.status = decodeStatus(await this.transport.read('status'));
    this.clock.setBoot(this.status.bootId ?? info.bootId);
    await this.transport.subscribe('event');
    await this.transport.subscribe('status');
    for (const channel of this.wanted) await this.transport.subscribe(channel);
    this.ready = true;
    this.generation += 1;
  }

  private failPending(error: Error): void {
    for (const waiter of this.pending.values()) waiter.reject(error);
    this.pending.clear();
  }

  private handlePacket(packet: Packet): void {
    try {
      switch (packet.channel) {
        case 'event': {
          const event = decodeEvent(packet.data);
          if (event.kind === 'log') this.emit('log', event.log);
          else if (event.kind !== 'unknown') {
            this.pending.get(`${event.kind}:${event.reqId}`)?.resolve({ event, arrivalMs: packet.arrivalMs });
          }
          return;
        }
        case 'status': {
          const status = decodeStatus(packet.data);
          // A delayed notification from before a reboot must not replace the current state.
          if (!this.clock.setBoot(status.bootId)) return;
          this.status = status;
          this.emit('status', status);
          return;
        }
        case 'imu': {
          if (!this.status) return;
          const batch = decodeImu(packet.data, this.status.imuConfig, this.clock, packet.arrivalMs, {
            forceBoundary: this.forceBoundary,
            qvar: this.info?.capabilities.qvar ?? false,
          });
          this.forceBoundary = false;
          if (batch) this.emit('imu', batch);
          return;
        }
        case 'touch': {
          const frame = decodeTouch(packet.data, this.clock, packet.arrivalMs);
          if (frame) this.emit('touch', frame);
          return;
        }
      }
    } catch (error) {
      this.decodeErrors += 1;
      this.onWarning(`Could not decode ${packet.channel} packet: ${String(error)}`);
    }
  }

  private handleLost(): void {
    if (this.closing) return;
    this.ready = false;
    const reason = this.disconnectReason ?? 'LINK_LOST';
    this.failPending(new RingDisconnected(`Disconnected (${reason}); command was not retried.`));
    if (this.reconnecting) return; // The running loop sees its attempt fail and retries.
    this.emit('connection', { type: 'disconnected', reason });
    if (this.disconnectReason || !this.reconnect || !this.info) return;
    void this.reconnectLoop(this.info.serial);
  }

  private async reconnectLoop(serial: string): Promise<void> {
    this.reconnecting = true;
    try {
      for (let attempt = 1; !this.closing; attempt += 1) {
        const policy = this.reconnect;
        if (!policy) return;
        if (policy.maxAttempts !== null && attempt > policy.maxAttempts) {
          this.emit('connection', {
            type: 'failed',
            error: new RingDisconnected('Reconnect attempts exhausted; scan and connect again.'),
          });
          return;
        }
        this.emit('connection', { type: 'reconnecting', attempt });
        await sleep(Math.min(policy.maxBackoffMs, policy.initialBackoffMs * 2 ** Math.min(attempt - 1, 20)));
        if (this.closing) return;
        try {
          await this.transport.disconnect();
          await this.handshake(serial);
          this.forceBoundary = true;
          void this.ensureClock(true);
          await this.restoreStream();
          this.emit('connection', { type: 'connected', serial });
          return;
        } catch (error) {
          this.ready = false;
          if (error instanceof RingIdentityChanged || error instanceof ProtocolMismatch) {
            await this.transport.disconnect().catch(() => {});
            this.emit('connection', { type: 'failed', error });
            return;
          }
          this.onWarning(`Reconnect ${attempt} failed: ${String(error)}`);
        }
      }
    } finally {
      this.reconnecting = false;
    }
  }

  private async restoreStream(): Promise<void> {
    if (!this.stream?.active) return;
    await this.setProfile(this.stream.profile);
    await this.setImuConfig(this.stream.config);
    await this.command({ kind: 'startStream' });
  }

  /**
   * How long a command round trip may take on the current link, at least
   * `minimumMs`. With peripheral latency the ring listens only every
   * (latency + 1) connection events when it has nothing to send. Allow that
   * plus two events for the reply, with 0.5 s of margin.
   */
  linkTimeoutMs(minimumMs = 0): number {
    const link = this.status?.link;
    if (!link || link.connIntervalMs <= 0) return minimumMs;
    return Math.max(minimumMs, (link.latency + 3) * link.connIntervalMs + 500);
  }

  private async command(
    body: CommandBody,
    options: { reply?: Exclude<ReplyKind, 'ack'>; timeoutMs?: number } = {},
  ): Promise<CommandResult> {
    const timeoutMs = this.linkTimeoutMs(options.timeoutMs ?? 2000);
    if (!this.ready) throw new RingDisconnected('Ring is not ready; wait for the connection before issuing commands.');
    // Zero is reserved for events the ring sends on its own.
    this.reqId = ((this.reqId + 1) >>> 0) || 1;
    const req = this.reqId;
    const kinds: ReplyKind[] = options.reply ? ['ack', options.reply] : ['ack'];
    const waiters = kinds.map(() => deferred<Reply>());
    kinds.forEach((kind, i) => this.pending.set(`${kind}:${req}`, waiters[i]!));
    const sentMs = performance.now();
    const remaining = (): number => timeoutMs - (performance.now() - sentMs);
    const link = this.status?.link;
    const on = link ? ` (link ${link.connIntervalMs} ms, latency ${link.latency})` : '';
    // The write is confirmed by the ring's Bluetooth stack, the answer is sent
    // by its firmware: which of the two is missing tells a stalled link from a
    // ring that is busy or whose notifications are lost.
    const unsent = (): Error =>
      new RingTimeoutError(
        `${body.kind} req_id=${req}: the link did not confirm the write within ${timeoutMs} ms${on}.`,
        'write',
      );
    const timedOut = (): Error =>
      new RingTimeoutError(`${body.kind} req_id=${req}: written, but no answer within ${timeoutMs} ms${on}.`, 'reply');
    try {
      await withTimeout(this.transport.write(encodeCommand(req, body)), timeoutMs, unsent);
      const ack = await withTimeout(waiters[0]!.promise, remaining(), timedOut);
      if (ack.event.kind === 'ack' && ack.event.status !== AckStatus.OK) {
        throw new RingCommandError(ack.event.status, ack.event.detail);
      }
      if (!options.reply) return null;
      const reply = await withTimeout(waiters[1]!.promise, remaining(), timedOut);
      return { event: reply.event, sentMs, arrivalMs: reply.arrivalMs };
    } finally {
      for (const kind of kinds) this.pending.delete(`${kind}:${req}`);
    }
  }

  /** Read the current status from the ring. */
  async refreshStatus(): Promise<DeviceStatus> {
    const status = decodeStatus(await this.transport.read('status'));
    this.status = status;
    this.clock.setBoot(status.bootId);
    this.emit('status', status);
    return status;
  }

  /** Turn touch or IMU notifications on. Re-applied after a reconnect. Touch needs no start command. */
  async enableNotifications(channel: 'imu' | 'touch'): Promise<void> {
    this.wanted.add(channel);
    if (this.ready) await this.transport.subscribe(channel);
  }

  async disableNotifications(channel: 'imu' | 'touch'): Promise<void> {
    this.wanted.delete(channel);
    if (this.ready) await this.transport.unsubscribe(channel);
  }

  /**
   * Validate against `info.capabilities` and apply all IMU settings.
   * Requesting orientation from a ring without the capability rejects with
   * Unsupported before anything is sent.
   */
  async setImuConfig(config: ImuConfig = DEFAULT_IMU_CONFIG): Promise<void> {
    const caps = this.requireInfo().capabilities;
    const wanted: Required<ImuConfig> = {
      odrHz: config.odrHz,
      accelFsG: config.accelFsG,
      gyroFsDps: config.gyroFsDps,
      batchSize: config.batchSize,
      orientation: config.orientation ?? false,
    };
    if (
      !caps.odrHz.includes(wanted.odrHz) ||
      !caps.accelFsG.includes(wanted.accelFsG) ||
      !caps.gyroFsDps.includes(wanted.gyroFsDps) ||
      !(caps.batchSize[0] <= wanted.batchSize && wanted.batchSize <= caps.batchSize[1])
    ) {
      throw new RangeError('IMU configuration is outside info.capabilities');
    }
    if (wanted.orientation && !caps.orientation) throw new Unsupported(NO_ORIENTATION);
    if (wanted.odrHz / wanted.batchSize > 200) {
      this.onWarning('Notification rate exceeds 200/s, more than most hosts accept; increase batchSize.');
    }
    await this.command({ kind: 'setImuConfig', config: wanted });
    if (this.status) {
      this.status = { ...this.status, imuConfig: { ...wanted } };
      this.emit('status', this.status);
    }
    if (this.stream) this.stream.config = { ...wanted };
  }

  /**
   * Apply touch thresholds and gain; resolves with the values read back.
   *
   * The ring stores the settings before acknowledging, so they survive a
   * reboot. A gain change (`sensitivity` or an electrode's effective
   * setting) recalibrates the sensor: keep fingers clear of the touch strip
   * until this resolves.
   *
   * `electrodeSensitivityOffset` and `electrodeGainPct` take six values each;
   * left out or empty, the ring keeps what it has. They need a ring with
   * protocol 0.1.1 or later: on an older one the call rejects with
   * Unsupported before anything is sent. The ring answers RingCommandError
   * with status 4 when `sensitivity` plus an offset it kept leaves 0..3.
   */
  async setTouchConfig(config: TouchConfig): Promise<Required<TouchConfig>> {
    const info = this.requireInfo();
    const scalars = [config.enterThreshold, config.holdThreshold, config.noiseFloor, config.releaseMs, config.sensitivity];
    if (
      !scalars.every(Number.isInteger) ||
      !(0 <= config.noiseFloor && config.noiseFloor < config.holdThreshold) ||
      !(config.holdThreshold < config.enterThreshold && config.enterThreshold <= 255) ||
      !(0 <= config.releaseMs && config.releaseMs <= 250) ||
      !(0 <= config.sensitivity && config.sensitivity <= 3)
    ) {
      throw new RangeError(
        'Require 0 <= noiseFloor < holdThreshold < enterThreshold <= 255; releaseMs 0..250; sensitivity 0..3',
      );
    }
    const offsets = [...(config.electrodeSensitivityOffset ?? [])];
    const gains = [...(config.electrodeGainPct ?? [])];
    const level = (offset: number): number => config.sensitivity + offset;
    if (
      offsets.length &&
      (offsets.length !== TOUCH_ELECTRODES || !offsets.every((v) => Number.isInteger(v) && 0 <= level(v) && level(v) <= 3))
    ) {
      throw new RangeError('electrodeSensitivityOffset: six integers, each sensitivity + offset within 0..3');
    }
    if (gains.length && (gains.length !== TOUCH_ELECTRODES || !gains.every((v) => Number.isInteger(v) && 25 <= v && v <= 400))) {
      throw new RangeError('electrodeGainPct: six integers within 25..400');
    }
    if ((offsets.length || gains.length) && info.protoVersion < ELECTRODE_TUNING_PROTO) {
      // Such a ring would skip the fields it does not know and still acknowledge.
      throw new Unsupported(
        `Per-electrode touch tuning needs a ring with protocol 0.1.1 or later (this one speaks ${info.protocol}).`,
      );
    }
    await this.command({ kind: 'setTouchConfig', config }, { timeoutMs: 8000 });
    const actual = (await this.refreshStatus()).touchConfig;
    const same = (want: number[], got: readonly number[]): boolean =>
      !want.length || (want.length === got.length && want.every((value, i) => value === got[i]));
    if (
      !actual ||
      actual.enterThreshold !== config.enterThreshold ||
      actual.holdThreshold !== config.holdThreshold ||
      actual.noiseFloor !== config.noiseFloor ||
      actual.releaseMs !== config.releaseMs ||
      actual.sensitivity !== config.sensitivity ||
      !same(offsets, actual.electrodeSensitivityOffset) ||
      !same(gains, actual.electrodeGainPct)
    ) {
      throw new RingCommandError(AckStatus.INVALID, 'Touch configuration readback differs from the request');
    }
    return actual;
  }

  /**
   * Re-acquire the touch baseline with the current settings; resolves with
   * them.
   *
   * The ring resets its touch controller, which takes a new baseline for
   * every electrode. Thresholds and gains are unchanged and nothing is
   * stored. Keep the strip untouched until this resolves (a few seconds):
   * whatever rests on it becomes the new zero. Use it when the idle readings
   * no longer sit near zero.
   *
   * Needs a ring with protocol 0.1.1 or later; an older one answers
   * RingCommandError with status 2.
   */
  async recalibrateTouch(): Promise<Required<TouchConfig> | null> {
    await this.command({ kind: 'recalibrateTouch' }, { timeoutMs: 8000 });
    return (await this.refreshStatus()).touchConfig;
  }

  /** Switch the stream profile; resolves with the link parameters actually negotiated. */
  async setProfile(profile: NamedProfile | CustomProfile): Promise<LinkParams> {
    let body: CommandBody;
    let target: StreamProfile;
    if (typeof profile === 'string') {
      const named = PROFILE_NAMES[profile] as StreamProfile | undefined;
      if (named === undefined) throw new RangeError(`Unknown profile '${String(profile)}'`);
      target = named;
      body = { kind: 'setStreamProfile', profile: target };
    } else {
      const c = profile;
      if (
        !(1 <= c.batchSize && c.batchSize <= 12) ||
        !(6 <= c.ciMin && c.ciMin <= c.ciMax && c.ciMax <= 3200) ||
        !(0 <= c.latency && c.latency <= 499) ||
        // The supervision timeout has to cover the longest silence the link allows.
        c.ciMax * (c.latency + 1) * 2500 >= 6_000_000 ||
        (c.phy !== 1 && c.phy !== 2) ||
        (c.onTxFull !== 0 && c.onTxFull !== 1) ||
        !(0 <= c.bufferMs && c.bufferMs <= 1000) ||
        !(0 <= c.motionGateDps && c.motionGateDps <= 100)
      ) {
        throw new RangeError('Invalid custom profile');
      }
      target = StreamProfile.CUSTOM;
      body = { kind: 'setStreamProfile', profile: target, custom: c };
    }
    if (!this.requireInfo().capabilities.profiles.includes(target)) {
      throw new RangeError('Profile is not in info.capabilities');
    }
    // The ring answers BUSY while an earlier change still waits for its
    // ProfileApplied, so profile changes go out one at a time.
    const run = this.profileLock.then(() => this.command(body, { reply: 'profileApplied' }));
    this.profileLock = run.catch(() => {});
    const event = (await run)!.event;
    if (event.kind !== 'profileApplied') throw new RingError('Unexpected reply to setStreamProfile');
    if (this.status) {
      this.status = { ...this.status, profile: target, link: event.link };
      this.emit('status', this.status);
    }
    if (this.stream && (profile === 'realtime' || profile === 'record')) this.stream.profile = profile;
    if (target === StreamProfile.REALTIME && event.link.connIntervalMs >= 30) {
      this.onWarning(`Host negotiated ${event.link.connIntervalMs} ms; realtime latency may be higher.`);
    }
    return event.link;
  }

  /**
   * Start the IMU stream: notifications, profile, sensor settings, then
   * start. `realtime` uses small batches for low latency, `record` large
   * ones (12 samples per packet instead of 2).
   *
   * `config` overrides individual sensor settings. `{ orientation: true }`
   * adds the on-device orientation quaternion to every sample and rejects
   * with Unsupported if the ring lacks it. Only one stream may run on a
   * session: a second start rejects with RingBusy.
   */
  async startImuStream(profile: 'realtime' | 'record' = 'realtime', config: Partial<ImuConfig> = {}): Promise<void> {
    if (this.stream) throw new RingBusy('The IMU stream is already running; stop it first.');
    const imuConfig: Required<ImuConfig> = {
      ...DEFAULT_IMU_CONFIG,
      batchSize: profile === 'record' ? 12 : 2,
      ...config,
    };
    if (imuConfig.orientation && !this.requireInfo().capabilities.orientation) throw new Unsupported(NO_ORIENTATION);
    const stream = { profile, config: imuConfig, active: false };
    this.stream = stream;
    try {
      await this.enableNotifications('imu');
      await this.setProfile(profile);
      await this.setImuConfig(imuConfig);
      await this.command({ kind: 'startStream' });
      stream.active = true;
    } catch (error) {
      if (this.stream === stream) this.stream = null;
      await this.disableNotifications('imu').catch(() => {});
      throw error;
    }
  }

  /**
   * Stop the IMU stream. With `idle` (default) the IMU notification is also
   * turned off and, unless touch is still being watched, the ring returns to
   * the IDLE profile. On IDLE the ring listens seldom, so the next commands
   * take longer: pass false when restarting soon, and the notification and
   * the current link stay.
   */
  async stopImuStream(idle = true): Promise<void> {
    if (!this.stream) return;
    this.stream = null;
    if (idle) this.wanted.delete('imu');
    if (!this.ready) return;
    try {
      await this.command({ kind: 'stopStream' });
    } finally {
      if (idle && this.ready) {
        try {
          await this.disableNotifications('imu');
          if (!this.wanted.has('touch')) await this.setProfile('idle');
        } catch (error) {
          this.onWarning(`Could not return to idle after the stream: ${message(error)}`);
        }
      }
    }
  }

  /** Persist the advertised name: 1 to 26 bytes of printable UTF-8. The name is for display only. */
  async setName(name: string): Promise<void> {
    const bytes = new TextEncoder().encode(name).length;
    if (bytes < 1 || bytes > 26 || NOT_PRINTABLE.test(name)) {
      throw new RangeError('Device name must contain 1 to 26 bytes of printable UTF-8');
    }
    await this.command({ kind: 'setDeviceName', name });
    if (this.info) this.info = { ...this.info, name };
  }

  /**
   * Calibrate the device-to-host clock mapping with eight four-timestamp
   * probes; resolves with the new calibration, which later samples are
   * stamped with (`calibrationId`). On failure the previous calibration
   * stays in use, with a growing uncertainty estimate.
   *
   * A call while a calibration is running joins that one.
   */
  syncClock(): Promise<ClockSync> {
    if (!this.clockRun) {
      this.clockRun = this.runClockSync().finally(() => {
        this.clockRun = null;
      });
    }
    return this.clockRun;
  }

  private async runClockSync(): Promise<ClockSync> {
    this.clock.syncing = true;
    const probes: ClockProbe[] = [];
    try {
      const generation = this.generation;
      for (let i = 0; i < CLOCK_PROBES; i += 1) {
        let reply: CommandResult;
        try {
          reply = await this.command({ kind: 'getDeviceTime' }, { reply: 'timeReply' });
        } catch (error) {
          if (error instanceof RingTimeoutError && probes.length) break;
          throw error;
        }
        if (generation !== this.generation) throw new RingDisconnected('Connection changed during clock calibration');
        const event = reply?.event;
        if (event?.kind !== 'timeReply' || !this.clock.setBoot(event.bootId)) continue;
        probes.push({
          hostSentMs: reply!.sentMs,
          hostReceivedMs: reply!.arrivalMs,
          devReceivedUs: event.tDevUs,
          devSentUs: event.tDevTxUs,
          bootId: event.bootId,
        });
      }
      const result = this.clock.calibrate(probes);
      this.emit('clockSync', result);
      return result;
    } catch (error) {
      this.clock.error = message(error);
      throw error;
    } finally {
      this.clock.syncing = false;
    }
  }

  /** Best-effort automatic calibration; data keeps flowing if it is unavailable. */
  private async ensureClock(force: boolean): Promise<void> {
    if (!this.autoClock || !this.ready || this.closing) return;
    const age = this.clock.snapshot().ageMs;
    if (!force && age !== null && age <= CLOCK_RENEW_MS) return;
    try {
      await this.syncClock();
    } catch (error) {
      if (!this.closing) this.onWarning(`Automatic clock calibration unavailable: ${message(error)}`);
    }
  }

  /** Persist the automatic standby and wake policy. */
  async setPowerPolicy(policy: PowerPolicy): Promise<void> {
    if (!Number.isInteger(policy.idleTimeoutS) || policy.idleTimeoutS < 0 || policy.idleTimeoutS > 604_800) {
      throw new RangeError('idleTimeoutS must be 0..604800');
    }
    if (!policy.wakeOnTouch && !policy.wakeOnMotion) {
      throw new RangeError('At least one wake source is required, or the ring could never be woken');
    }
    await this.command({ kind: 'setPowerPolicy', policy });
  }

  /**
   * Enter standby once acknowledged; the connection ends and is not
   * re-established. The ring wakes on touch or motion, as allowed by its
   * power policy. Waking a ring is always a physical event; the SDK cannot
   * do it.
   */
  async standby(options: { confirm: true }): Promise<void> {
    requireConfirm(options, 'standby', 'the ring disconnects and stays off until touched or moved');
    await this.command({ kind: 'power', action: PowerAction.STANDBY });
    this.disconnectReason = 'STANDBY';
  }

  /**
   * Enter ship mode: the battery is cut off and only a charger wakes the
   * ring. The device accepts this only while it is on the charger, unless
   * `info.capabilities.power.shipOnBattery` is true.
   */
  async ship(options: { confirm: true }): Promise<void> {
    requireConfirm(options, 'ship', 'only connecting a charger can wake the ring afterwards');
    await this.command({ kind: 'power', action: PowerAction.SHIP });
    this.disconnectReason = 'SHIP';
  }

  /**
   * Reboot and wait until the same ring is connected again, even when
   * automatic reconnection is off.
   *
   * A hard reboot power-cycles through the PMIC; where that is unavailable
   * the SDK falls back to a soft reboot. The resolved value says which one
   * happened.
   */
  async reboot(options: { confirm: true; hard?: boolean; timeoutMs?: number }): Promise<'soft' | 'hard'> {
    requireConfirm(options, 'reboot', 'the ring drops the connection while it restarts');
    const previous = this.reconnect;
    this.reconnect = previous ?? DEFAULT_RECONNECT;
    try {
      let hard = options.hard ?? false;
      const generation = this.generation;
      if (hard && !this.requireInfo().capabilities.power.hardResetOnBattery) {
        if (!(await this.refreshStatus()).battery.vinPresent) {
          this.onWarning('Hard reset unavailable on battery; using soft reboot.');
          hard = false;
        }
      }
      try {
        await this.command({ kind: 'power', action: hard ? PowerAction.REBOOT_HARD : PowerAction.REBOOT_SOFT });
      } catch (error) {
        if (!hard || !(error instanceof RingCommandError) || error.status !== AckStatus.UNSUPPORTED) throw error;
        this.onWarning('PMIC unavailable; using soft reboot.');
        hard = false;
        await this.command({ kind: 'power', action: PowerAction.REBOOT_SOFT });
      }
      const deadline = performance.now() + (options.timeoutMs ?? 60_000);
      while (this.generation === generation || !this.ready) {
        if (this.closing) throw new RingDisconnected('Ring session closed.');
        if (performance.now() >= deadline) {
          throw new RingTimeoutError('Reboot did not reconnect in time; scan for the ring again.');
        }
        await sleep(100);
      }
      return hard ? 'hard' : 'soft';
    } finally {
      this.reconnect = previous;
    }
  }

  private requireInfo(): DeviceInfo {
    if (!this.info) throw new RingDisconnected('Ring is not connected yet.');
    return this.info;
  }
}
