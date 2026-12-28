// WebRTC calls: a full mesh of RTCPeerConnections per conversation, media
// encrypted hop-to-hop by DTLS-SRTP (the server never sees it). Signaling
// envelopes are sealed under the conversation's era with the ether-call AAD
// and relayed blind by the server, so the ring and the SDP are as opaque to
// it as the chat bodies are. Calls are ephemeral: nothing persists, and
// leaving the messages view hangs up.
//
// Mesh roles: every member already in a call answers a newcomer's `join`
// with its own `offer` (existing members are the offerers — no glare
// negotiation), the newcomer answers, `ice` trickles after. `ring` starts
// the 45s window; `cancel`/`busy`/`leave` close it out.

import { api } from '../api';
import { openCallSignal, sealCallSignal } from '../chat-crypto';
import { clear, h } from '../dom';
import { icon } from '../icons';
import { toast } from './toast';

export type CallMedia = 'audio' | 'video';

// What the call manager needs from the messages view: the era keys and the
// conversation roster live there.
export interface CallHost {
  me: string;
  eraKey(cid: string): Promise<CryptoKey | null>;
  memberIds(cid: string): string[];
  memberName(id: string): string;
}

interface CallSignal {
  v: 1;
  sid: string; // dedupe id — fed redelivery can duplicate a frame
  call: string;
  t: 'ring' | 'cancel' | 'join' | 'leave' | 'busy' | 'offer' | 'answer' | 'ice';
  from: string;
  media?: CallMedia;
  n?: number; // per-sender sequence (protocol headroom; dedupe is by sid)
  iat?: number; // issued-at seconds: replayed sealed envelopes age out
  sdp?: string;
  cand?: RTCIceCandidateInit;
}

interface Peer {
  pc: RTCPeerConnection;
  offerer: boolean;
  pendingIce: RTCIceCandidateInit[];
  remoteReady: boolean;
}

const RING_TIMEOUT_MS = 45_000;
const MAX_SIGNAL_AGE_S = 60;

export function createCallManager(host: CallHost) {
  let state: 'idle' | 'ringing-out' | 'ringing-in' | 'active' = 'idle';
  let cid = '';
  let callId = '';
  let media: CallMedia = 'audio';
  let seq = 0;
  let ringTimer = 0;
  const seen = new Set<string>();
  const busyPeers = new Set<string>(); // ring-out: callees that answered busy
  const peers = new Map<string, Peer>(); // member id -> connection
  let local: MediaStream | null = null;
  let micMuted = false;
  let camOff = false;
  // Overlapping envelopes would interleave state transitions across their
  // awaits: every signal is handled on one promise chain, in order.
  let handleChain: Promise<void> = Promise.resolve();

  // ---- overlay (body-level: pane rebuilds cannot touch it) ---------------

  const overlay = h('div', { class: 'call-overlay' });
  const tiles = h('div', { class: 'call-tiles' });
  const status = h('span', { class: 'call-status' });
  const micBtn = h('button', { class: 'icon-btn call-ctl', type: 'button', title: 'Mute' },
    icon('mic'));
  const camBtn = h('button', { class: 'icon-btn call-ctl', type: 'button', title: 'Camera' },
    icon('video'));
  const screenBtn = h('button', { class: 'icon-btn call-ctl', type: 'button', title: 'Share screen' },
    icon('screen'));
  const hangBtn = h('button', { class: 'icon-btn call-ctl danger', type: 'button', title: 'Hang up' },
    icon('phoneOff'));
  overlay.append(h('div', { class: 'call-bar' }, status, micBtn, camBtn, screenBtn, hangBtn), tiles);
  let overlayLive = false;

  function showOverlay(ringingText: string): void {
    if (!overlayLive) {
      document.body.append(overlay);
      overlayLive = true;
    }
    overlay.classList.toggle('ringing', state === 'ringing-out');
    status.textContent = ringingText;
    micBtn.disabled = camBtn.disabled = screenBtn.disabled = state !== 'active';
  }

  function hideOverlay(): void {
    overlay.remove();
    overlayLive = false;
    clear(tiles);
  }

  micBtn.addEventListener('click', () => {
    micMuted = !micMuted;
    for (const track of local?.getAudioTracks() ?? []) {
      track.enabled = !micMuted;
    }
    micBtn.innerHTML = icon(micMuted ? 'micOff' : 'mic').innerHTML;
    micBtn.title = micMuted ? 'Unmute' : 'Mute';
    micBtn.classList.toggle('off', micMuted);
  });
  camBtn.addEventListener('click', () => {
    camOff = !camOff;
    for (const track of local?.getVideoTracks() ?? []) {
      track.enabled = !camOff;
    }
    camBtn.classList.toggle('off', camOff);
  });
  hangBtn.addEventListener('click', () => {
    void hangup();
  });

  function refreshTiles(): void {
    clear(tiles);
    for (const [id, peer] of peers) {
      const stream = new MediaStream();
      for (const receiver of peer.pc.getReceivers()) {
        try {
          stream.addTrack(receiver.track);
        } catch {
          /* an ended track cannot be reattached */
        }
      }
      const label = id === host.me ? 'you' : host.memberName(id);
      const video = document.createElement('video');
      video.className = 'call-tile';
      video.autoplay = true;
      video.playsInline = true;
      video.srcObject = stream;
      tiles.append(h('div', { class: 'call-tile-box' }, video,
        h('span', { class: 'call-tile-name' }, label)));
      void video.play().catch(() => {});
    }
    tiles.classList.toggle('show', peers.size > 0 && state === 'active');
  }

  // ---- signaling ---------------------------------------------------------

  // cid and callId are parameters, not the live lets: an await inside (the
  // era key fetch) must never seal or post under a conversation the call
  // moved on to.
  async function signal(payload: Omit<CallSignal, 'v' | 'sid' | 'call' | 'from' | 'n'>,
                        to: string[], convoId: string = cid,
                        callIdArg: string = callId): Promise<void> {
    if (to.length === 0) return;
    seq += 1;
    const full: CallSignal = {
      v: 1, sid: crypto.randomUUID(), call: callIdArg, from: host.me, n: seq,
      iat: Math.floor(Date.now() / 1000), ...payload,
    };
    const key = await host.eraKey(convoId);
    if (key == null) throw new Error('chat key unavailable');
    const sealed = await sealCallSignal(key, convoId,
      new TextEncoder().encode(JSON.stringify(full)));
    await api.postCallSignal(convoId, to, sealed.blob, sealed.iv);
  }

  const others = (): string[] => host.memberIds(cid).filter((id) => id !== host.me);

  // ---- peer connections --------------------------------------------------

  function newPeer(peerId: string, offerer: boolean): Peer {
    const old = peers.get(peerId);
    if (old != null) {
      // A renegotiation race replaced this peer's connection: close the old
      // one or it lingers, its handlers still acting under the same id.
      try {
        old.pc.close();
      } catch {
        /* already closed */
      }
    }
    // Host candidates only: Ether runs on a LAN, and a STUN/TURN relay
    // would put the server back inside the media path.
    const pc = new RTCPeerConnection({ iceServers: [] });
    const peer: Peer = { pc, offerer, pendingIce: [], remoteReady: false };
    peers.set(peerId, peer);
    for (const track of local?.getTracks() ?? []) {
      pc.addTrack(track, local!);
    }
    pc.onicecandidate = (event) => {
      if (event.candidate != null) {
        void signal({ t: 'ice', cand: event.candidate.toJSON() }, [peerId])
          .catch(() => {});
      }
    };
    pc.ontrack = () => refreshTiles();
    pc.onconnectionstatechange = () => {
      if (pc.connectionState === 'failed' || pc.connectionState === 'closed') {
        void dropPeer(peerId);
        refreshTiles();
      }
    };
    return peer;
  }

  async function offerTo(peerId: string): Promise<void> {
    const peer = newPeer(peerId, true);
    const offer = await peer.pc.createOffer();
    await peer.pc.setLocalDescription(offer);
    await signal({ t: 'offer', sdp: peer.pc.localDescription?.sdp }, [peerId]);
  }

  async function acceptOffer(peerId: string, sdp: string): Promise<void> {
    let peer = peers.get(peerId);
    if (peer == null) {
      peer = newPeer(peerId, false);
    }
    await peer.pc.setRemoteDescription({ type: 'offer', sdp });
    peer.remoteReady = true;
    for (const cand of peer.pendingIce.splice(0)) {
      await peer.pc.addIceCandidate(cand).catch(() => {});
    }
    const answer = await peer.pc.createAnswer();
    await peer.pc.setLocalDescription(answer);
    await signal({ t: 'answer', sdp: peer.pc.localDescription?.sdp }, [peerId]);
  }

  async function dropPeer(peerId: string): Promise<void> {
    const peer = peers.get(peerId);
    if (peer == null) return;
    peers.delete(peerId);
    peer.pc.close();
    if (peers.size === 0 && state === 'active') {
      // Everyone else is gone: the call ends by itself.
      teardown();
      toast('The call ended', 'info');
    }
  }

  // ---- lifecycle ---------------------------------------------------------

  async function acquireMedia(wantVideo: boolean): Promise<void> {
    local = await navigator.mediaDevices.getUserMedia({
      audio: true,
      video: wantVideo ? { width: { ideal: 640 }, height: { ideal: 480 } } : false,
    });
    micMuted = false;
    camOff = false;
    micBtn.innerHTML = icon('mic').innerHTML;
    camBtn.classList.remove('off');
  }

  async function start(convoId: string, wantMedia: CallMedia): Promise<void> {
    if (state !== 'idle') {
      toast('You are already in a call', 'error');
      return;
    }
    const targets = host.memberIds(convoId).filter((id) => id !== host.me);
    if (targets.length === 0) {
      toast('No one to call yet', 'error');
      return;
    }
    cid = convoId;
    callId = crypto.randomUUID();
    media = wantMedia;
    busyPeers.clear();
    try {
      await acquireMedia(wantMedia === 'video');
    } catch (err) {
      toast(`Microphone unavailable: ${(err as Error).message}`, 'error');
      return;
    }
    state = 'ringing-out';
    showOverlay(`Calling ${host.memberName(targets[0])}…`);
    await signal({ t: 'ring', media }, targets).catch((err) => {
      toast((err as Error).message, 'error');
      teardown();
    });
    clearTimeout(ringTimer);
    ringTimer = window.setTimeout(() => {
      if (state !== 'ringing-out') return;
      void signal({ t: 'cancel' }, others()).catch(() => {});
      teardown();
      toast('No one answered', 'info');
    }, RING_TIMEOUT_MS);
  }

  async function hangup(): Promise<void> {
    if (state === 'idle') return;
    await signal({ t: 'leave' }, others()).catch(() => {});
    teardown();
  }

  function teardown(): void {
    clearTimeout(ringTimer);
    for (const peer of peers.values()) {
      peer.pc.close();
    }
    peers.clear();
    for (const track of local?.getTracks() ?? []) {
      track.stop();
    }
    local = null;
    // Screen capture rides outside the peer tracks: stop it or the capture
    // indicator stays on after the call is gone.
    for (const track of screenStream?.getTracks() ?? []) {
      track.stop();
    }
    screenStream = null;
    screenBtn.classList.remove('off');
    state = 'idle';
    cid = '';
    callId = '';
    busyPeers.clear();
    // `seen` survives the call: a replayed sealed envelope from the last ring
    // must stay a duplicate until its sid ages out of the 500-deep window.
    hideOverlay();
  }

  // Ringing-in UI: a modal dialog like every other Ether prompt.
  function showRinging(signal_: CallSignal): void {
    const caller = host.memberName(signal_.from);
    const label = signal_.media === 'video' ? 'Video call' : 'Voice call';
    const backdrop = h('div', { class: 'modal-backdrop call-ring' });
    const done = (): void => {
      backdrop.remove();
    };
    const accept = h('button', { class: 'btn primary', type: 'button' }, 'Join');
    accept.addEventListener('click', () => {
      done();
      void join();
    });
    const decline = h('button', { class: 'btn ghost', type: 'button' }, 'Dismiss');
    decline.addEventListener('click', () => {
      done();
      state = 'idle'; // stay available; the caller's timeout ends the ring
      hideOverlay();
    });
    backdrop.append(h('div', { class: 'modal call-ring-box' },
      h('div', { class: 'modal-head' }, h('h2', null, label)),
      h('p', { class: 'p-muted' }, `${caller} is calling.`),
      h('div', { class: 'row-between' }, decline, accept)));
    backdrop.addEventListener('click', (event) => {
      if (event.target === backdrop) {
        // Same as Dismiss: a half-removed modal with live ring state would
        // silently swallow every following ring.
        done();
        state = 'idle';
        hideOverlay();
      }
    });
    document.body.append(backdrop);
  }

  async function join(): Promise<void> {
    if (state !== 'ringing-in') return;
    clearTimeout(ringTimer);
    try {
      await acquireMedia(media === 'video');
    } catch (err) {
      toast(`Microphone unavailable: ${(err as Error).message}`, 'error');
      state = 'idle';
      return;
    }
    state = 'active';
    showOverlay('Connected');
    await signal({ t: 'join' }, others());
    // Existing members answer with offers; until they do, the peer set is
    // empty and the tiles stay hidden.
  }

  async function handle(signal_: CallSignal, signalCid: string): Promise<void> {
    if (seen.has(signal_.sid)) return;
    seen.add(signal_.sid);
    if (seen.size > 500) {
      seen.clear();
    }
    // Freshness: a sealed body older than a minute is a replayed ring or a
    // useless SDP, and both should be refused outright.
    if (signal_.iat == null) return;
    {
      const now = Math.floor(Date.now() / 1000);
      if (now - signal_.iat > MAX_SIGNAL_AGE_S || signal_.iat - now > 5) return;
    }
    if (signal_.call !== callId || state === 'idle') {
      // A ring starts a session only from idle; a ring for someone else's
      // call still deserves a busy so the caller never rings a busy peer
      // out for the full 45 seconds.
      if (signal_.t === 'ring') {
        if (state === 'idle' && signal_.from !== host.me) {
          cid = signalCid;
          callId = signal_.call;
          media = signal_.media ?? 'audio';
          state = 'ringing-in';
          showOverlay('');
          showRinging(signal_);
          clearTimeout(ringTimer);
          ringTimer = window.setTimeout(() => {
            if (state !== 'ringing-in') return;
            state = 'idle';
            hideOverlay();
            document.querySelector('.call-ring')?.remove();
          }, RING_TIMEOUT_MS);
        } else if (state !== 'idle') {
          await signal({ t: 'busy' }, [signal_.from], signalCid, signal_.call).catch(() => {});
        }
      }
      return;
    }
    if (signalCid !== cid) return; // in-call signals come from this conversation only
    switch (signal_.t) {
      case 'ring':
        // `state` re-reads as string: it mutates across the awaits above and
        // the compiler's narrowing is static.
        if ((state as string) !== 'idle') {
          await signal({ t: 'busy' }, [signal_.from]).catch(() => {});
        }
        break;
      case 'cancel':
        if (state === 'ringing-in') {
          state = 'idle';
          hideOverlay();
          document.querySelector('.call-ring')?.remove();
          toast('The call was cancelled', 'info');
        } else if (state === 'ringing-out') {
          teardown();
        }
        break;
      case 'busy':
        if (state === 'ringing-out') {
          // One busy callee does not end a group ring; only when every
          // target has declined does the caller stand down.
          busyPeers.add(signal_.from);
          if (others().length > busyPeers.size) {
            break;
          }
          clearTimeout(ringTimer);
          await signal({ t: 'cancel' }, others()).catch(() => {});
          teardown();
          toast(`${host.memberName(signal_.from)} is busy`, 'info');
        }
        break;
      case 'join':
        if (state !== 'active') return;
        // Every existing member offers to the newcomer (offerer role).
        await offerTo(signal_.from).catch(() => {});
        showOverlay('Connected');
        break;
      case 'offer':
        if (state !== 'active' || signal_.sdp == null) return;
        await acceptOffer(signal_.from, signal_.sdp).catch(() => {});
        break;
      case 'answer':
        if (state !== 'active' || signal_.sdp == null) return;
        {
          const peer = peers.get(signal_.from);
          if (peer == null) return;
          await peer.pc.setRemoteDescription({ type: 'answer', sdp: signal_.sdp });
          peer.remoteReady = true;
          for (const cand of peer.pendingIce.splice(0)) {
            await peer.pc.addIceCandidate(cand).catch(() => {});
          }
        }
        break;
      case 'ice':
        if (state !== 'active' || signal_.cand == null) return;
        {
          const peer = peers.get(signal_.from);
          if (peer == null) return;
          if (!peer.remoteReady) {
            peer.pendingIce.push(signal_.cand);
          } else {
            await peer.pc.addIceCandidate(signal_.cand).catch(() => {});
          }
        }
        break;
      case 'leave':
        if (state === 'active') {
          await dropPeer(signal_.from);
        } else if (state === 'ringing-in') {
          state = 'idle';
          hideOverlay();
          document.querySelector('.call-ring')?.remove();
        }
        break;
    }
  }

  function onEnvelope(raw: unknown): void {
    const envelope = raw as { cid?: string; from?: string; blob?: string; iv?: string };
    if (envelope?.cid == null || envelope.blob == null || envelope.iv == null) return;
    void (async () => {
      const key = await host.eraKey(envelope.cid!);
      if (key == null) return; // no held era: the signal is unreadable noise
      let signal_: CallSignal;
      try {
        const bytes = await openCallSignal(key, envelope.cid!,
          { blob: envelope.blob!, iv: envelope.iv! });
        signal_ = JSON.parse(new TextDecoder().decode(bytes)) as CallSignal;
      } catch {
        return; // wrong era or corrupt: nothing joinable here
      }
      if (envelope.from != null && signal_.from !== envelope.from) {
        return; // the server stamped `from`; a mismatched sealed body is junk
      }
      handleChain = handleChain
        .then(() => handle(signal_, envelope.cid!))
        .catch(() => {});
    })();
  }

  // Screen share: a second outbound video track per peer, renegotiated in
  // place. Both sides toggling at once is rare; last writer wins (no polite
  // rollback dance for v1).
  let screenStream: MediaStream | null = null;
  screenBtn.addEventListener('click', () => {
    void (async () => {
      if (state !== 'active') return;
      if (screenStream != null) {
        for (const track of screenStream.getTracks()) {
          track.stop();
        }
        for (const peer of peers.values()) {
          for (const sender of peer.pc.getSenders()) {
            if (sender.track != null && screenStream.getTracks().includes(sender.track)) {
              peer.pc.removeTrack(sender);
            }
          }
        }
        screenStream = null;
        screenBtn.classList.remove('off');
      } else {
        try {
          screenStream = await navigator.mediaDevices.getDisplayMedia({ video: true });
        } catch {
          return;
        }
        screenStream.getVideoTracks()[0].addEventListener('ended', () => {
          screenBtn.click();
        });
        for (const peer of peers.values()) {
          for (const track of screenStream.getTracks()) {
            peer.pc.addTrack(track, screenStream!);
          }
        }
        screenBtn.classList.add('off');
      }
      for (const [peerId, peer] of peers) {
        const offer = await peer.pc.createOffer();
        await peer.pc.setLocalDescription(offer);
        await signal({ t: 'offer', sdp: peer.pc.localDescription?.sdp }, [peerId])
          .catch(() => {});
      }
    })();
  });

  function hangupForNav(): void {
    void hangup();
  }

  return { start, onEnvelope, hangupForNav };
}

export type CallManager = ReturnType<typeof createCallManager>;
