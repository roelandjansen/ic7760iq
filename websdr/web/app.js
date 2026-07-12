// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// app.js -- WebSDR browser client.
//
// Wire format: see websdr/include/control.h (uplink, text "k=v;k=v") and
// websdr/include/downlink.h (downlink, binary, first byte = type tag).

const DL_TYPE_AUDIO = 1;
const DL_TYPE_METER = 2;
const DL_TYPE_WATERFALL = 3;

const els = {
	connectBtn: document.getElementById('connect-btn'),
	status: document.getElementById('status'),
	freq: document.getElementById('freq'),
	freqVal: document.getElementById('freq-val'),
	mode: document.getElementById('mode'),
	bw: document.getElementById('bw'),
	bwVal: document.getElementById('bw-val'),
	volume: document.getElementById('volume'),
	meterBar: document.getElementById('meter-bar'),
	meterVal: document.getElementById('meter-val'),
	waterfall: document.getElementById('waterfall'),
};

let ws = null;
let audioCtx = null;
let workletNode = null;
let gainNode = null;
let serverAudioRate = 12000; // overwritten by the server's "rate=" handshake frame
let freqBoundHz = 0;         // overwritten by the server's "bands=" handshake frame
let ctxRate = 48000;

const wfCtx = els.waterfall.getContext('2d');

//
// Control uplink -- debounced so a slider drag doesn't flood the socket.
//

let ctlTimer = null;
function sendControl() {
	if (!ws || ws.readyState !== WebSocket.OPEN) return;
	clearTimeout(ctlTimer);
	ctlTimer = setTimeout(() => {
		const msg = `freq=${els.freq.value};mode=${els.mode.value};bw=${els.bw.value}`;
		ws.send(msg);
	}, 40);
}

els.freq.addEventListener('input', () => {
	els.freqVal.textContent = `${els.freq.value} Hz`;
	sendControl();
});
els.mode.addEventListener('change', sendControl);
els.bw.addEventListener('input', () => {
	els.bwVal.textContent = `${els.bw.value} Hz`;
	sendControl();
});
els.volume.addEventListener('input', () => {
	if (gainNode) gainNode.gain.value = parseFloat(els.volume.value);
});

//
// Audio setup. Volume lives entirely client-side (GainNode) -- see the
// original plan doc: zero round-trip, the server never needs to know it.
//

async function setupAudio() {
	audioCtx = new AudioContext();
	ctxRate = audioCtx.sampleRate;
	await audioCtx.audioWorklet.addModule('pcm-worklet.js');

	workletNode = new AudioWorkletNode(audioCtx, 'pcm-playback');
	gainNode = audioCtx.createGain();
	gainNode.gain.value = parseFloat(els.volume.value);

	workletNode.connect(gainNode).connect(audioCtx.destination);
}

//
// Naive linear-interpolation resample from the server's PCM rate to the
// AudioContext's actual device rate. TODO: for a fixed small integer ratio
// (context rate is almost always 48000; server rate depends on the
// audio_stride truncation in client.c) a polyphase resampler would sound
// better -- linear is adequate for a first pass and keeps this file simple.
//

function resample(int16, fromRate, toRate) {
	if (fromRate === toRate) {
		const out = new Float32Array(int16.length);
		for (let i = 0; i < int16.length; i++) out[i] = int16[i] / 32768;
		return out;
	}
	const ratio = toRate / fromRate;
	const outLen = Math.floor(int16.length * ratio);
	const out = new Float32Array(outLen);
	for (let i = 0; i < outLen; i++) {
		const srcPos = i / ratio;
		const i0 = Math.floor(srcPos);
		const i1 = Math.min(i0 + 1, int16.length - 1);
		const frac = srcPos - i0;
		const s0 = int16[i0] / 32768;
		const s1 = int16[i1] / 32768;
		out[i] = s0 + (s1 - s0) * frac;
	}
	return out;
}

//
// Waterfall rendering -- scrolls down one row per received frame, matching
// the classic WebSDR look. Bin 0 = low edge of the IQ span, bin N-1 = high
// edge (matches the server's FFT bin order once waterfall.c's TODO FFT
// step is filled in -- until then this paints whatever bins[] currently
// holds, which is a flat floor per the current placeholder).
//

function drawWaterfallRow(bins) {
	const w = els.waterfall.width;
	const h = els.waterfall.height;

	const img = wfCtx.getImageData(0, 0, w, h - 1);
	wfCtx.putImageData(img, 0, 1);

	const row = wfCtx.createImageData(w, 1);
	for (let x = 0; x < w; x++) {
		const bin = bins[Math.floor((x / w) * bins.length)];
		// simple blue -> yellow -> red heat ramp
		const v = bin;
		const r = Math.min(255, v * 2);
		const g = Math.min(255, Math.max(0, v * 2 - 128));
		const b = Math.max(0, 128 - v);
		const o = x * 4;
		row.data[o] = r; row.data[o + 1] = g; row.data[o + 2] = b; row.data[o + 3] = 255;
	}
	wfCtx.putImageData(row, 0, 0);
}

//
// WebSocket wiring
//

function connect() {
	const proto = location.protocol === 'https:' ? 'wss' : 'ws';
	ws = new WebSocket(`${proto}://${location.host}/ws`);
	ws.binaryType = 'arraybuffer';

	ws.onopen = async () => {
		els.status.textContent = 'connected';
		if (!audioCtx) await setupAudio();
		sendControl();
	};

	ws.onclose = () => { els.status.textContent = 'disconnected'; };
	ws.onerror = () => { els.status.textContent = 'error'; };

	ws.onmessage = (ev) => {
		if (typeof ev.data === 'string') {
			// handshake text frame: "rate=<hz>;bands=<hz>"
			for (const tok of ev.data.split(';')) {
				const [k, v] = tok.split('=');
				if (k === 'rate') serverAudioRate = parseInt(v, 10);
				if (k === 'bands') {
					freqBoundHz = parseInt(v, 10);
					els.freq.min = -freqBoundHz;
					els.freq.max = freqBoundHz;
				}
			}
			return;
		}

		const buf = new Uint8Array(ev.data);
		const type = buf[0];

		if (type === DL_TYPE_AUDIO) {
			const pcm = new Int16Array(ev.data, 1, (buf.length - 1) / 2);
			const f32 = resample(pcm, serverAudioRate, ctxRate);
			workletNode.port.postMessage(f32, [f32.buffer]);
		} else if (type === DL_TYPE_METER) {
			const view = new DataView(ev.data);
			const dbfs = view.getFloat32(1, true);
			const pct = Math.max(0, Math.min(100, (dbfs + 100) )); // -100..0 dBFS -> 0..100%
			els.meterBar.style.width = `${pct}%`;
			els.meterVal.textContent = `${dbfs.toFixed(1)} dBFS`;
		} else if (type === DL_TYPE_WATERFALL) {
			const view = new DataView(ev.data);
			const nBins = view.getUint16(1, true);
			const bins = new Uint8Array(ev.data, 3, nBins);
			drawWaterfallRow(bins);
		}
	};
}

els.connectBtn.addEventListener('click', () => {
	if (ws && ws.readyState === WebSocket.OPEN) {
		ws.close();
		els.connectBtn.textContent = 'Connect';
	} else {
		connect();
		els.connectBtn.textContent = 'Disconnect';
	}
});
