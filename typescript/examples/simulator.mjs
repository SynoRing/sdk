// Stream IMU samples with orientation and touch frames from a simulated ring:
// no hardware and no Bluetooth needed.
//
//     pnpm build
//     node examples/simulator.mjs
//
// With a real ring only the transport differs: in a browser, replace
// `new SimulatedRing(...)` by `await WebBluetoothTransport.request()` from
// '@synolabs/ringsdk/web-bluetooth'.
import { RingSession, Tare } from '@synolabs/ringsdk';
import { SimulatedRing } from '@synolabs/ringsdk/sim';

const ring = new SimulatedRing({ qvar: true });
const session = new RingSession(ring, { onWarning: (message) => console.warn('warning:', message) });

session.on('connection', (event) => console.log('connection:', event.type));
await session.open();

const { info, status } = session;
console.log(`${info.name}  serial ${info.serial}  protocol ${info.protocol}  battery ${status.battery.percent} %`);

// Zeroing happens here, in the SDK: the first pose becomes the reference.
const tare = new Tare();
let samples = 0;
session.on('imu', (batch) => {
  for (const sample of batch.samples) {
    if (!tare.reference && batch.seq > 0) tare.zero(sample.orientation);
    if (samples++ % 60 !== 0) continue;
    const [roll, pitch, yaw] = tare.apply(sample.orientation).toEuler();
    const [ax, ay, az] = sample.accelG;
    console.log(
      `t=${(sample.tDevUs / 1e6).toFixed(3)} s  accel ${ax.toFixed(2)} ${ay.toFixed(2)} ${az.toFixed(2)} g  ` +
        `roll ${roll.toFixed(1)} pitch ${pitch.toFixed(1)} yaw ${yaw.toFixed(1)} deg  qvar ${sample.qvarMv.toFixed(1)} mV`,
    );
  }
});
let lastPosition = null;
session.on('touch', (frame) => {
  if (frame.position !== lastPosition) {
    console.log(frame.active ? `touch at ${frame.position.toFixed(2)}  counts ${frame.sensors.join(' ')}` : 'released');
  }
  lastPosition = frame.position;
});

await session.enableNotifications('touch');
await session.startImuStream('realtime', { orientation: true });

// A finger slides along the simulated strip.
for (let step = 0; step <= 4; step += 1) {
  ring.touchAt(step / 4);
  await new Promise((resolve) => setTimeout(resolve, 250));
}
ring.touchAt(null);
await new Promise((resolve) => setTimeout(resolve, 150));

const clock = session.clock.snapshot();
console.log(`clock: ${clock.state}, uncertainty ${Math.round(clock.uncertaintyUs ?? 0)} us`);

await session.close();
