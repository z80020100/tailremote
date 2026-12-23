import test from 'node:test';
import assert from 'node:assert/strict';

globalThis.window ??= { addEventListener() {}, removeEventListener() {} };
globalThis.document ??= {
  documentElement: { lang: 'en' },
  getElementById: () => null,
  addEventListener() {},
  removeEventListener() {},
};
globalThis.localStorage ??= { getItem: () => null, setItem() {}, removeItem() {} };
globalThis.sessionStorage ??= { getItem: () => null, setItem() {}, removeItem() {} };
globalThis.location = { protocol: 'https:', host: 'host.example:7443' };

class FakeSocket {
  static last = null;
  bufferedAmount = 0;
  sent = [];
  closed = false;
  constructor(url) {
    this.url = url;
    FakeSocket.last = this;
  }
  send(data) {
    this.sent.push(Array.from(data));
  }
  close() {
    this.closed = true;
  }
}

class FakeDecoder {
  static all = [];
  state = 'unconfigured';
  configs = [];
  chunks = [];
  constructor(init) {
    this.init = init;
    new.target.all.push(this);
  }
  configure(config) {
    this.configs.push(config);
    this.state = 'configured';
  }
  decode(chunk) {
    if (this.state !== 'configured') throw new Error('The decoder is not configured.');
    this.chunks.push(chunk);
  }
  close() {
    this.state = 'closed';
  }
}

class FakeTrack {
  static last = null;
  kind = 'video';
  written = [];
  stopped = false;
  writable = { getWriter: () => ({ write: async (frame) => { this.written.push(frame); } }) };
  constructor() {
    FakeTrack.last = this;
  }
  stop() {
    this.stopped = true;
  }
}

class FakeAudioDecoder extends FakeDecoder {
  static all = [];
  decode(chunk) {
    super.decode(chunk);
    this.init.output({
      duration: 20000,
      numberOfFrames: 960,
      numberOfChannels: 2,
      sampleRate: 48000,
      copyTo: (samples, { planeIndex }) => samples.fill(chunk.data[planeIndex]),
      close() {},
    });
  }
}

class FakeAudioContext {
  static last = null;
  currentTime = 0;
  state = 'running';
  destination = {};
  resumed = 0;
  started = [];
  constructor(options) {
    this.options = options;
    FakeAudioContext.last = this;
  }
  async resume() {
    this.resumed++;
  }
  close() {
    this.state = 'closed';
  }
}

class FakeChunk {
  constructor(init) {
    Object.assign(this, init);
  }
}

globalThis.WebSocket = FakeSocket;
globalThis.VideoDecoder = FakeDecoder;
globalThis.AudioDecoder = FakeAudioDecoder;
globalThis.MediaStreamTrackGenerator = FakeTrack;
globalThis.EncodedVideoChunk = FakeChunk;
globalThis.EncodedAudioChunk = FakeChunk;
globalThis.AudioContext = FakeAudioContext;
globalThis.AudioBuffer = class {
  constructor({ length, numberOfChannels }) {
    this.channels = Array.from({ length: numberOfChannels }, () => new Float32Array(length));
  }
  getChannelData(channel) {
    return this.channels[channel];
  }
};
globalThis.AudioBufferSourceNode = class {
  constructor(context, { buffer }) {
    this.context = context;
    this.buffer = buffer;
  }
  connect(target) {
    this.target = target;
  }
  start(at) {
    assert.equal(this.target, this.context.destination);
    this.context.started.push({ at: Math.round(at * 1000), levels: this.buffer.channels.map((samples) => samples.at(-1)) });
  }
};

const { avcCodecString, createStreamConnection, streamTransportSupported } = await import('../web/stream-transport.js');
const { readInboundVideoDiag } = await import('../web/session.js');
const { decodeHostMessage } = await import('../web/input-sender.js');

const SPS = [0, 0, 0, 1, 0x67, 0x64, 0x00, 0x32, 0xac];
const KEYFRAME = [...SPS, 0, 0, 0, 1, 0x68, 0xee, 0, 0, 0, 1, 0x65, 0x88];
const DELTA = [0, 0, 0, 1, 0x41, 0x9a];
const videoMessage = (flags, hostStampMs, unit) =>
  Uint8Array.of(0x01, flags, hostStampMs >>> 24, hostStampMs >>> 16, hostStampMs >>> 8, hostStampMs, ...unit).buffer;
const audioMessage = (...opus) => Uint8Array.of(0x04, ...opus).buffer;
const textMessage = (text) => Uint8Array.of(0x02, ...new TextEncoder().encode(text)).buffer;

const fakeVideo = (muted) => Object.assign(new EventTarget(), { muted });

function openConnection(video = fakeVideo(false)) {
  FakeDecoder.all.length = 0;
  FakeAudioDecoder.all.length = 0;
  FakeAudioContext.last = null;
  const connection = createStreamConnection(video);
  const events = [];
  connection.ontrack = ({ track }) => events.push('track:' + track.kind);
  connection.onconnectionstatechange = () => events.push(connection.connectionState + '/' + connection.iceConnectionState);
  const channel = connection.createDataChannel('input');
  channel.addEventListener('open', () => events.push('channel-open'));
  channel.addEventListener('close', () => events.push('channel-close'));
  connection.open('session/1');
  const socket = FakeSocket.last;
  socket.onopen();
  return { connection, channel, socket, events, track: FakeTrack.last };
}

test('streamTransportSupported needs the decoder and the track generator', () => {
  assert.equal(streamTransportSupported(), true);
  globalThis.MediaStreamTrackGenerator = undefined;
  try {
    assert.equal(streamTransportSupported(), false);
  } finally {
    globalThis.MediaStreamTrackGenerator = FakeTrack;
  }
});

test('avcCodecString reads the profile and the level from the SPS', () => {
  assert.equal(avcCodecString(Uint8Array.from(KEYFRAME)), 'avc1.640032');
  assert.equal(avcCodecString(Uint8Array.of(0, 0, 1, 0x09, 0xf0, 0, 0, 1, 0x27, 0x42, 0xe0, 0x1f, 0x8c)), 'avc1.42e01f');
  assert.equal(avcCodecString(Uint8Array.from(DELTA)), '');
});

test('open connects the session socket and reports the track, the state, and the input channel', () => {
  const { connection, channel, socket, events } = openConnection();
  assert.equal(socket.url, 'wss://host.example:7443/api/sessions/session%2F1/socket');
  assert.equal(socket.binaryType, 'arraybuffer');
  assert.deepEqual(events, ['connecting/checking', 'track:video', 'connected/connected', 'channel-open']);
  assert.equal(channel.readyState, 'open');
  assert.equal(connection.createDataChannel('mouse').readyState, 'connecting');
});

test('a keyframe configures the decoder and each received frame is acked', async () => {
  const { connection, socket, track } = openConnection();
  const [decoder] = FakeDecoder.all;

  socket.onmessage({ data: videoMessage(0, 100, DELTA) });
  assert.equal(decoder.chunks.length, 0);
  socket.onmessage({ data: videoMessage(1, 0x01020304, KEYFRAME) });
  socket.onmessage({ data: videoMessage(0, 0x01020325, DELTA) });

  assert.deepEqual(decoder.configs, [{ codec: 'avc1.640032', optimizeForLatency: true }]);
  assert.deepEqual(
    decoder.chunks.map((chunk) => [chunk.type, chunk.timestamp, Array.from(chunk.data)]),
    [['key', 0x01020304 * 1000, KEYFRAME], ['delta', 0x01020325 * 1000, DELTA]],
  );
  assert.deepEqual(socket.sent, [[0x06, 0, 0, 0, 100], [0x06, 1, 2, 3, 4], [0x06, 1, 2, 3, 0x25]]);

  const frame = { displayWidth: 1920, displayHeight: 1080 };
  decoder.init.output(frame);
  assert.deepEqual(track.written, [frame]);
  assert.deepEqual(await readInboundVideoDiag(connection), {
    framesDecoded: 1,
    framesReceived: 3,
    packetsReceived: 3,
    packetsLost: 0,
    codec: 'video/H264',
  });
  const inbound = (await connection.getStats()).get('video');
  assert.equal(inbound.framesDropped, 1);
  assert.equal(inbound.bytesReceived, 3 * 6 + 2 * DELTA.length + KEYFRAME.length);
  assert.deepEqual([inbound.frameWidth, inbound.frameHeight], [1920, 1080]);
});

test('a decoder failure starts a new decoder and requests a keyframe', () => {
  const { socket } = openConnection();
  const [failed] = FakeDecoder.all;
  socket.onmessage({ data: videoMessage(1, 1, KEYFRAME) });
  socket.sent.length = 0;

  failed.state = 'closed';
  failed.init.error(new Error('decode failed'));
  failed.init.error(new Error('decode failed'));
  assert.equal(FakeDecoder.all.length, 2);
  assert.deepEqual(socket.sent, [[0x05]]);

  const second = FakeDecoder.all[1];
  socket.onmessage({ data: videoMessage(0, 2, DELTA) });
  assert.equal(second.chunks.length, 0);
  socket.onmessage({ data: videoMessage(1, 3, KEYFRAME) });
  assert.deepEqual(second.chunks.map((chunk) => chunk.type), ['key']);

  second.decode = () => {
    throw new Error('The chunk is not valid.');
  };
  socket.sent.length = 0;
  socket.onmessage({ data: videoMessage(0, 4, DELTA) });
  assert.equal(FakeDecoder.all.length, 3);
  assert.equal(second.state, 'closed');
  assert.deepEqual(socket.sent, [[0x06, 0, 0, 0, 4], [0x05]]);
});

test('the input channel frames text and binary messages in both directions', () => {
  const { channel, socket } = openConnection();
  channel.send('video-ready');
  channel.send(Uint8Array.of(7, 8, 9).subarray(1));
  channel.send(Uint8Array.of(5, 6).buffer);
  assert.deepEqual(socket.sent, [[0x02, ...new TextEncoder().encode('video-ready')], [0x03, 8, 9], [0x03, 5, 6]]);

  const messages = [];
  channel.onmessage = ({ data }) => messages.push(data);
  socket.onmessage({ data: textMessage('direction-switched') });
  socket.onmessage({ data: Uint8Array.of(0x03, 0x10, 1).buffer });
  assert.equal(messages[0], 'direction-switched');
  assert.deepEqual(decodeHostMessage(messages[1]), { type: 'cursor-embedded', embedded: true });
});

test('the input channel reports a drained socket to the input sender', (t) => {
  t.mock.timers.enable({ apis: ['setInterval'] });
  const { channel, socket } = openConnection();
  let drained = 0;
  channel.onbufferedamountlow = () => drained++;

  socket.bufferedAmount = 12;
  channel.send('request-keyframe');
  assert.equal(channel.bufferedAmount, 12);
  t.mock.timers.tick(8);
  assert.equal(drained, 0);
  socket.bufferedAmount = 0;
  t.mock.timers.tick(8);
  assert.equal(drained, 1);
  t.mock.timers.tick(40);
  assert.equal(drained, 1);
});

// Delivers one packet of sound at each given time and returns the time at which each packet starts.
function playSound(socket, arrivalsMs) {
  const context = FakeAudioContext.last;
  context.started.length = 0;
  for (const ms of arrivalsMs) {
    context.currentTime = ms / 1000;
    socket.onmessage({ data: audioMessage(3, 5) });
  }
  return context.started.map(({ at }) => at);
}

const every20ms = (count, startMs) => Array.from({ length: count }, (_, i) => startMs + i * 20);

test('sound starts once the output device runs and each packet follows the one before', () => {
  const { socket } = openConnection();
  assert.deepEqual(FakeAudioContext.last.options, { sampleRate: 48000 });
  assert.deepEqual(playSound(socket, [0, 13, 13, 99]), []);

  assert.deepEqual(playSound(socket, [1000, 1025, 1040, 1055]), [1060, 1080, 1100, 1120]);
  assert.deepEqual(FakeAudioContext.last.started[0].levels, [3, 5]);
  const [decoder] = FakeAudioDecoder.all;
  assert.deepEqual(decoder.configs, [{ codec: 'opus', sampleRate: 48000, numberOfChannels: 2 }]);
  assert.deepEqual(decoder.chunks.map((chunk) => [chunk.type, Array.from(chunk.data)]), Array(4).fill(['key', [3, 5]]));

  // The queue ran out during a gap.
  assert.deepEqual(playSound(socket, [2000, 2020]), [2060, 2080]);
});

test('a burst of late sound queues at most 200 ms', () => {
  const { socket } = openConnection();
  const started = playSound(socket, Array(50).fill(1000));
  assert.deepEqual(started.slice(0, 7), [1060, 1080, 1100, 1120, 1140, 1160, 1180]);
  assert.ok(started.at(-1) <= 1200, `the last packet starts at ${started.at(-1)} ms`);
  assert.deepEqual(playSound(socket, [1050]), [started.at(-1) + 20]);
});

test('sound gives up the part of its queue that no packet needed for a while', () => {
  const { socket } = openConnection();
  const queueMs = (packets, startMs) => {
    const arrivals = every20ms(packets, startMs);
    const started = playSound(socket, arrivals);
    return started.at(-1) - arrivals.at(-1);
  };
  playSound(socket, Array(6).fill(1000));
  assert.equal(queueMs(400, 1020), 160);
  assert.ok(queueMs(600, 1020 + 400 * 20) <= 80);

  // A path that delivers six packets at a time keeps the queue.
  const batches = every20ms(1800, 30000).map((ms) => Math.floor(ms / 120) * 120);
  assert.equal(playSound(socket, batches).length, batches.length);
});

test('the output device starts before the first sound and only for a video that is not muted', () => {
  const video = fakeVideo(true);
  const { socket } = openConnection(video);
  const setMuted = (muted) => {
    video.muted = muted;
    video.dispatchEvent(new Event('volumechange'));
  };
  setMuted(true);
  socket.onmessage({ data: audioMessage(1, 1) });
  video.muted = false;
  socket.onmessage({ data: audioMessage(1, 1) });
  assert.equal(FakeAudioContext.last, null);

  setMuted(false);
  assert.notEqual(FakeAudioContext.last, null);
  assert.deepEqual(playSound(socket, [1000]), [1060]);
  setMuted(true);
  assert.deepEqual(playSound(socket, [1020]), []);

  openConnection();
  assert.notEqual(FakeAudioContext.last, null);

  const silent = openConnection(video);
  silent.connection.close();
  setMuted(false);
  assert.equal(FakeAudioContext.last, null);
});

test('a suspended output resumes with the sound button and not with each packet', () => {
  const video = fakeVideo(false);
  const { socket } = openConnection(video);
  const context = FakeAudioContext.last;
  assert.equal(context.resumed, 1);
  playSound(socket, [1000, 1020]);
  assert.equal(context.resumed, 1);
  video.dispatchEvent(new Event('volumechange'));
  assert.equal(context.resumed, 2);
  assert.equal(FakeAudioContext.last, context);
});

test('sound survives a packet that the decoder rejects', () => {
  const { socket } = openConnection();
  playSound(socket, [1000]);
  const [failed] = FakeAudioDecoder.all;
  failed.state = 'closed';
  failed.init.error(new Error('decode failed'));
  assert.deepEqual(playSound(socket, [1020]), [1080]);
  assert.equal(FakeAudioDecoder.all.length, 2);
});

test('a socket that closes fails the connection and close releases the decoders, the track, and the sound output', () => {
  const { connection, channel, socket, events, track } = openConnection();
  playSound(socket, [1000]);
  events.length = 0;
  socket.onclose();
  assert.deepEqual(events, ['channel-close', 'failed/failed']);
  assert.equal(channel.readyState, 'closed');

  connection.close();
  assert.equal(connection.connectionState, 'closed');
  assert.equal(socket.closed, true);
  assert.equal(FakeDecoder.all[0].state, 'closed');
  assert.equal(track.stopped, true);
  assert.equal(FakeAudioDecoder.all[0].state, 'closed');
  assert.equal(FakeAudioContext.last.state, 'closed');
});

test('a closed connection ignores the socket', () => {
  const { connection, socket, events } = openConnection();
  events.length = 0;
  connection.close();
  socket.onmessage({ data: videoMessage(1, 1, KEYFRAME) });
  socket.onclose();
  assert.deepEqual(events, ['channel-close']);
  assert.equal(FakeDecoder.all.length, 1);
  assert.deepEqual(socket.sent, []);
});
