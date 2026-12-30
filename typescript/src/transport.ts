// The seam between the protocol and a platform's Bluetooth stack.
//
// The SDK ships two implementations: the Web Bluetooth transport
// (`@synolabs/ringsdk/web-bluetooth`) and the simulated ring
// (`@synolabs/ringsdk/sim`). Any other stack can be plugged in by
// implementing this interface.

export type NotifyChannel = 'imu' | 'status' | 'event' | 'touch';
export type ReadChannel = 'info' | 'status';

/** One notification payload with its arrival time. */
export interface Packet {
  channel: NotifyChannel;
  data: Uint8Array;
  /** Host monotonic clock (`performance.now()`) at arrival, milliseconds. */
  arrivalMs: number;
}

/**
 * The ring's firmware update service (MCUmgr SMP over Bluetooth): one
 * characteristic that takes writes without response and answers in
 * notifications. `@synolabs/ringsdk/firmware` speaks the protocol on top.
 */
export interface SmpChannel {
  /**
   * The longest value one write may carry (the ATT MTU minus 3), when the
   * platform knows it. Left out, the client measures it.
   */
  readonly maxWriteLength?: number;

  /** Write without response. Values go out in the order of the calls. */
  write(data: Uint8Array): Promise<void>;

  /** Set by the client. Called for every notification, in order. */
  onData: ((data: Uint8Array) => void) | null;

  /** Stop the notifications. The link stays up. */
  close(): Promise<void>;
}

export interface Transport {
  /** Platform identifier of the device, empty until known. */
  readonly address: string;

  /** Open the link and discover the ring service. Rejects with RingNotFound when no ring answers. */
  connect(): Promise<void>;

  /** Close the link. Safe to call when already closed. */
  disconnect(): Promise<void>;

  /** Read the INFO or STATUS characteristic. */
  read(channel: ReadChannel): Promise<Uint8Array>;

  /** Write to the command characteristic and wait for the link-layer response. */
  write(data: Uint8Array): Promise<void>;

  /** Enable notifications. A second call for the same channel is a no-op. */
  subscribe(channel: NotifyChannel): Promise<void>;

  /** Disable notifications. */
  unsubscribe(channel: NotifyChannel): Promise<void>;

  /**
   * Open the firmware update service on the open link. Optional: a transport
   * without it cannot update firmware.
   */
  smp?(): Promise<SmpChannel>;

  /** Set by the session. Called for every notification. */
  onPacket: ((packet: Packet) => void) | null;

  /** Set by the session. Called once each time an open link goes down. */
  onDisconnect: (() => void) | null;
}
