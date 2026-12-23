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
    FakeDecoder.all.push(this);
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

globalThis.WebSocket = FakeSocket;
globalThis.VideoDecoder = FakeDecoder;
globalThis.MediaStreamTrackGenerator = FakeTrack;
globalThis.EncodedVideoChunk = class {
  constructor(init) {
    Object.assign(this, init);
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
const textMessage = (text) => Uint8Array.of(0x02, ...new TextEncoder().encode(text)).buffer;

function openConnection() {
  FakeDecoder.all.length = 0;
  const connection = createStreamConnection();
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

test('a socket that closes fails the connection and close releases the decoder and the track', () => {
  const { connection, channel, socket, events, track } = openConnection();
  events.length = 0;
  socket.onclose();
  assert.deepEqual(events, ['channel-close', 'failed/failed']);
  assert.equal(channel.readyState, 'closed');

  connection.close();
  assert.equal(connection.connectionState, 'closed');
  assert.equal(socket.closed, true);
  assert.equal(FakeDecoder.all[0].state, 'closed');
  assert.equal(track.stopped, true);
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
