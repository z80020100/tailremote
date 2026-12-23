const MSG_VIDEO = 0x01;
const MSG_TEXT = 0x02;
const MSG_BINARY = 0x03;
const MSG_AUDIO = 0x04;
const MSG_KEYFRAME_REQUEST = 0x05;
const MSG_ACK = 0x06;
const FLAG_KEYFRAME = 0x01;
const VIDEO_HEADER_BYTES = 6;
const DRAIN_POLL_MS = 4;
const AUDIO_WARMUP_S = 0.1;
const AUDIO_START_QUEUE_S = 0.06;
const AUDIO_MAX_QUEUE_S = 0.2;
const AUDIO_TRIM_PACKETS = 500;
const utf8Encoder = new TextEncoder();
const utf8Decoder = new TextDecoder();

export function streamTransportSupported() {
  return typeof VideoDecoder === 'function' && typeof MediaStreamTrackGenerator === 'function';
}

export function avcCodecString(annexB) {
  for (let i = 0; i + 6 < annexB.length; i++) {
    if (annexB[i] === 0 && annexB[i + 1] === 0 && annexB[i + 2] === 1 && (annexB[i + 3] & 0x1f) === 7) {
      return 'avc1.' + Array.from(annexB.subarray(i + 4, i + 7), (b) => b.toString(16).padStart(2, '0')).join('');
    }
  }
  return '';
}

// Plays the Opus packets of the host. In Chrome a sound track on the <video> stays late by the time that the output device took to start.
function createSoundPlayer(video) {
  let context = null;
  let decoder = null;
  let playAt = 0;
  let packets = 0;
  let shortestQueue = Infinity;
  let surplus = 0;

  const play = (data) => {
    const now = context.currentTime;
    const seconds = data.duration / 1e6;
    if (playAt < now) playAt = now + AUDIO_START_QUEUE_S;
    const queued = playAt - now;
    shortestQueue = Math.min(shortestQueue, queued);
    // Late packets leave a longer queue behind. Skip the part that no packet needed for a while.
    if (++packets % AUDIO_TRIM_PACKETS === 0) {
      surplus = shortestQueue - AUDIO_START_QUEUE_S;
      shortestQueue = Infinity;
    }
    if (queued > AUDIO_MAX_QUEUE_S || surplus >= seconds) {
      surplus -= seconds;
      data.close();
      return;
    }
    const buffer = new AudioBuffer({ length: data.numberOfFrames, numberOfChannels: data.numberOfChannels, sampleRate: data.sampleRate });
    for (let channel = 0; channel < data.numberOfChannels; channel++) {
      data.copyTo(buffer.getChannelData(channel), { planeIndex: channel, format: 'f32-planar' });
    }
    data.close();
    const source = new AudioBufferSourceNode(context, { buffer });
    source.connect(context.destination);
    source.start(playAt);
    playAt += seconds;
  };

  const startOutput = () => {
    if (video.muted) return;
    context ??= new AudioContext({ sampleRate: 48000 });
    context.resume().catch(() => {});
  };
  // An output device takes a while to start and would miss the first sound of a quiet host.
  video.addEventListener('volumechange', startOutput);
  startOutput();

  return {
    receive(opus) {
      // The clock jumps ahead and then stands still until the output device runs. Sound from that time would stay late.
      if (video.muted || !context || context.currentTime < AUDIO_WARMUP_S) return;
      if (!decoder || decoder.state === 'closed') {
        decoder = new AudioDecoder({ output: play, error: () => {} });
        decoder.configure({ codec: 'opus', sampleRate: 48000, numberOfChannels: 2 });
      }
      decoder.decode(new EncodedAudioChunk({ type: 'key', timestamp: 0, data: opus }));
    },
    close() {
      video.removeEventListener('volumechange', startOutput);
      if (decoder && decoder.state !== 'closed') decoder.close();
      context?.close();
    },
  };
}

// Stands in for RTCPeerConnection when the viewer has no UDP path to the host.
export function createStreamConnection(video) {
  const received = { bytesReceived: 0, framesReceived: 0, framesDecoded: 0, framesDropped: 0, frameWidth: 0, frameHeight: 0 };
  let socket = null;
  let decoder = null;
  let codec = '';
  let track = null;
  let frames = null;
  let drainTimer = 0;
  const sound = createSoundPlayer(video);

  const channel = new EventTarget();
  channel.readyState = 'connecting';
  Object.defineProperty(channel, 'bufferedAmount', { get: () => socket?.bufferedAmount ?? 0 });

  const send = (type, payload) => {
    const message = new Uint8Array(1 + payload.byteLength);
    message[0] = type;
    message.set(payload, 1);
    socket.send(message);
    if (drainTimer) return;
    // A WebSocket has no bufferedamountlow event and the input sender holds a pointer move until one fires.
    drainTimer = setInterval(() => {
      if (channel.readyState === 'open' && socket.bufferedAmount > 0) return;
      clearInterval(drainTimer);
      drainTimer = 0;
      if (channel.readyState === 'open') channel.onbufferedamountlow?.();
    }, DRAIN_POLL_MS);
  };

  channel.send = (data) => {
    if (typeof data === 'string') send(MSG_TEXT, utf8Encoder.encode(data));
    else send(MSG_BINARY, ArrayBuffer.isView(data) ? new Uint8Array(data.buffer, data.byteOffset, data.byteLength) : new Uint8Array(data));
  };

  const closeChannel = () => {
    clearInterval(drainTimer);
    drainTimer = 0;
    if (channel.readyState === 'closed') return;
    channel.readyState = 'closed';
    channel.dispatchEvent(new Event('close'));
  };

  const startDecoder = () => {
    if (decoder && decoder.state !== 'closed') decoder.close();
    codec = '';
    const started = new VideoDecoder({
      output: (frame) => {
        received.framesDecoded++;
        received.frameWidth = frame.displayWidth;
        received.frameHeight = frame.displayHeight;
        // The track closes each frame that it accepts.
        frames.write(frame).catch(() => frame.close());
      },
      error: () => {
        if (decoder === started && connection.connectionState === 'connected') restartDecoder();
      },
    });
    decoder = started;
  };

  const restartDecoder = () => {
    startDecoder();
    send(MSG_KEYFRAME_REQUEST, new Uint8Array(0));
  };

  const receiveVideo = (message) => {
    if (message.byteLength < VIDEO_HEADER_BYTES) return;
    // The host measures the path from this ack. It drops frames while acks arrive late.
    send(MSG_ACK, message.subarray(2, VIDEO_HEADER_BYTES));
    received.framesReceived++;
    received.bytesReceived += message.byteLength;
    const keyframe = (message[1] & FLAG_KEYFRAME) !== 0;
    const unit = message.subarray(VIDEO_HEADER_BYTES);
    try {
      const keyframeCodec = keyframe ? avcCodecString(unit) : '';
      if (keyframeCodec && keyframeCodec !== codec) {
        decoder.configure({ codec: keyframeCodec, optimizeForLatency: true });
        codec = keyframeCodec;
      }
      if (!codec) {
        received.framesDropped++;
        return;
      }
      const hostStampMs = new DataView(message.buffer, message.byteOffset).getUint32(2);
      decoder.decode(new EncodedVideoChunk({ type: keyframe ? 'key' : 'delta', timestamp: hostStampMs * 1000, data: unit }));
    } catch {
      restartDecoder();
    }
  };

  const setState = (state) => {
    connection.connectionState = state;
    connection.oniceconnectionstatechange?.();
    connection.onconnectionstatechange?.();
  };

  const connection = {
    connectionState: 'new',
    get iceConnectionState() {
      return connection.connectionState === 'connecting' ? 'checking' : connection.connectionState;
    },
    // The host opens only the input channel. The input sender then puts pointer moves on that channel.
    createDataChannel(label) {
      return label === 'input' ? channel : Object.assign(new EventTarget(), { readyState: 'connecting' });
    },
    open(sessionID) {
      const scheme = location.protocol === 'https:' ? 'wss:' : 'ws:';
      socket = new WebSocket(`${scheme}//${location.host}/api/sessions/${encodeURIComponent(sessionID)}/socket`);
      socket.binaryType = 'arraybuffer';
      setState('connecting');
      socket.onopen = () => {
        track = new MediaStreamTrackGenerator({ kind: 'video' });
        frames = track.writable.getWriter();
        startDecoder();
        connection.ontrack?.({ track });
        setState('connected');
        channel.readyState = 'open';
        channel.dispatchEvent(new Event('open'));
      };
      socket.onmessage = ({ data }) => {
        if (connection.connectionState !== 'connected') return;
        const message = new Uint8Array(data);
        if (message[0] === MSG_VIDEO) receiveVideo(message);
        else if (message[0] === MSG_AUDIO) sound.receive(message.subarray(1));
        else if (message[0] === MSG_TEXT) channel.onmessage?.({ data: utf8Decoder.decode(message.subarray(1)) });
        else if (message[0] === MSG_BINARY) channel.onmessage?.({ data: message.subarray(1) });
      };
      socket.onclose = () => {
        if (connection.connectionState === 'closed') return;
        closeChannel();
        setState('failed');
      };
    },
    async getStats() {
      return new Map([
        ['video', {
          id: 'video',
          type: 'inbound-rtp',
          kind: 'video',
          codecId: 'codec',
          timestamp: performance.now(),
          packetsReceived: received.framesReceived,
          packetsLost: 0,
          ...received,
        }],
        ['codec', { id: 'codec', type: 'codec', mimeType: 'video/H264' }],
      ]);
    },
    close() {
      if (connection.connectionState === 'closed') return;
      connection.connectionState = 'closed';
      closeChannel();
      socket?.close();
      if (decoder && decoder.state !== 'closed') decoder.close();
      track?.stop();
      sound.close();
    },
  };
  return connection;
}
