// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// pcm-worklet.js -- AudioWorkletProcessor that plays server PCM16 audio.
//
// Runs on the audio render thread, not the main thread -- required for
// glitch-free playback (ScriptProcessorNode is deprecated and jittery).
// The main thread (app.js) pushes decoded Float32 chunks in via
// port.postMessage(); this ring buffer absorbs WebSocket delivery jitter.
//
// TODO: the ring is fixed-size and simply drops on overflow (server
// sending faster than playback drains, e.g. after a reconnect burst) --
// fine for now, revisit if that proves audible.

class PcmPlaybackProcessor extends AudioWorkletProcessor {
	constructor() {
		super();
		this.ringSize = sampleRate * 2; // ~2s ring, `sampleRate` is a Worklet global
		this.ring = new Float32Array(this.ringSize);
		this.writePos = 0;
		this.readPos = 0;
		this.available = 0;

		this.port.onmessage = (ev) => {
			const chunk = ev.data; // Float32Array
			for (let i = 0; i < chunk.length; i++) {
				this.ring[this.writePos] = chunk[i];
				this.writePos = (this.writePos + 1) % this.ringSize;
				if (this.available < this.ringSize) {
					this.available++;
				} else {
					// overflow: drop oldest sample (advance readPos too)
					this.readPos = (this.readPos + 1) % this.ringSize;
				}
			}
		};
	}

	process(inputs, outputs) {
		const out = outputs[0][0]; // mono
		for (let i = 0; i < out.length; i++) {
			if (this.available > 0) {
				out[i] = this.ring[this.readPos];
				this.readPos = (this.readPos + 1) % this.ringSize;
				this.available--;
			} else {
				out[i] = 0; // underrun: silence rather than stale/garbage data
			}
		}
		return true; // keep the processor alive
	}
}

registerProcessor('pcm-playback', PcmPlaybackProcessor);
