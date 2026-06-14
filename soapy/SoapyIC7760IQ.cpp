// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// SoapyIC7760IQ.cpp  --  SoapySDR support module for the IC-7760 I/Q bridge.
//
// Thin C++ shim over the C transport library (ftdev.[ch] / civ.[ch]). It maps
// the SoapySDR RX-stream model onto ftdev_start()/ring_read()/ftdev_stop() and
// routes setFrequency()/setSampleRate()/activate via the CI-V helpers. One RX
// channel, native CS16 (the device's int16 I I Q Q is the native wire format),
// fixed 1.92 Msps. Band (MAIN/SUB) is a device-open argument.
//
// Build: SOAPY_SDR_MODULE_UTIL in soapy/CMakeLists.txt links this against the
// transport sources and libusb. After `make install` the device enumerates as
// driver=ic7760iq in every Soapy-aware app (GQRX, SDR++, SDRangel, GNU Radio).

#include <SoapySDR/Device.hpp>
#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Logger.hpp>

#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <stdexcept>

// ftdev.h includes ring.h, whose inline bodies use C11 <stdatomic.h> (_Atomic)
// and will not compile under C++. ftdev.h only needs struct ring as an
// incomplete pointer type, so pre-claim ring.h's include guard and forward-
// declare the type. All ring access goes through the C-compiled shim instead.
#define IC7760_RING_H
struct ring;

extern "C" {
#include "ftdev.h"
#include "civ.h"
#include "ring_shim.h"
}

//
// Module-wide constants
//

#define IC7760_DRIVER_KEY	"ic7760iq"
#define IC7760_HW_KEY		"IC-7760"

#define IQ_CENTER_DEFAULT_HZ	14260000.0	// arbitrary HF start point
#define RING_CAP_BYTES		(1u << 24)	// 16 MiB SPSC ring (~2.2 s of I/Q)
#define XFER_COUNT		8
#define XFER_SIZE		65536		// 64 KiB, multiple of 512

//
// band argument: "main" (default) -> CI-V band 0 / I/Q mode 1
//                "sub"            -> CI-V band 1 / I/Q mode 2
//

static int band_civ(int band) { return band; }		// 0/1 for civ_set_freq
static int band_iqmode(int band) { return band + 1; }	// 1/2 for civ_iq_output

/***********************************************************************
 * Device class
 **********************************************************************/

class SoapyIC7760IQ : public SoapySDR::Device
{
public:
	explicit SoapyIC7760IQ(const SoapySDR::Kwargs &args)
	{
		band_ = 0;
		auto it = args.find("band");
		if (it != args.end() && (it->second == "sub" || it->second == "1"))
			band_ = 1;

		int err = 0;
		dev_ = ftdev_open(&err);
		if (!dev_)
			throw std::runtime_error(
				"ftdev_open failed (libusb err " + std::to_string(err) +
				"): is the IC-7760 connected and is 0c26:004b accessible?");

		ring_ = ic7760_ring_new(RING_CAP_BYTES);
		if (!ring_) {
			ftdev_close(dev_);
			dev_ = nullptr;
			throw std::runtime_error("ring alloc failed");
		}

		// Seed the cached centre from the rig so the first readout is honest.
		uint64_t f = civ_get_freq(dev_, band_civ(band_));
		center_hz_ = f ? (double)f : IQ_CENTER_DEFAULT_HZ;

		running_ = false;
		SoapySDR::log(SOAPY_SDR_INFO, "IC-7760 I/Q bridge opened");
	}

	~SoapyIC7760IQ(void) override
	{
		if (dev_) {
			if (running_) ftdev_stop(dev_);
			civ_iq_off(dev_);
			ftdev_close(dev_);
		}
		ic7760_ring_delete(ring_);
	}

	//
	// Identification
	//

	std::string getDriverKey(void) const override { return IC7760_DRIVER_KEY; }
	std::string getHardwareKey(void) const override { return IC7760_HW_KEY; }

	SoapySDR::Kwargs getHardwareInfo(void) const override
	{
		SoapySDR::Kwargs info;
		info["band"] = band_ ? "sub" : "main";
		info["origin"] = "https://github.com/PA3MET/ic7760iq";
		return info;
	}

	//
	// Channels — single RX, no TX
	//

	size_t getNumChannels(const int dir) const override
	{
		return dir == SOAPY_SDR_RX ? 1 : 0;
	}

	bool getFullDuplex(const int, const size_t) const override { return false; }

	//
	// Stream formats — native CS16 (int16 I, int16 Q). CF32 offered for apps
	// that prefer floats; the conversion lives in readStream.
	//

	std::vector<std::string> getStreamFormats(const int, const size_t) const override
	{
		return { SOAPY_SDR_CS16, SOAPY_SDR_CF32 };
	}

	std::string getNativeStreamFormat(const int, const size_t, double &fullScale) const override
	{
		fullScale = 32767.0;
		return SOAPY_SDR_CS16;
	}

	//
	// Stream setup / teardown
	//

	SoapySDR::Stream *setupStream(
		const int direction,
		const std::string &format,
		const std::vector<size_t> &channels,
		const SoapySDR::Kwargs &) override
	{
		if (direction != SOAPY_SDR_RX)
			throw std::runtime_error("IC-7760 I/Q is RX-only");
		if (!channels.empty() && !(channels.size() == 1 && channels[0] == 0))
			throw std::runtime_error("IC-7760 I/Q exposes a single channel (0)");

		if (format == SOAPY_SDR_CS16)       fmt_f32_ = false;
		else if (format == SOAPY_SDR_CF32)  fmt_f32_ = true;
		else throw std::runtime_error("unsupported format: " + format);

		// Opaque handle is just this device; one stream at a time.
		return reinterpret_cast<SoapySDR::Stream *>(this);
	}

	void closeStream(SoapySDR::Stream *) override
	{
		if (running_) deactivateStream(nullptr, 0, 0);
	}

	size_t getStreamMTU(SoapySDR::Stream *) const override
	{
		// In complex samples. 64 KiB / 4 B = 16384 complex samples per xfer.
		return XFER_SIZE / IQ_BYTES_PER_SAMPLE;
	}

	int activateStream(
		SoapySDR::Stream *,
		const int flags,
		const long long,
		const size_t) override
	{
		if (flags != 0) return SOAPY_SDR_NOT_SUPPORTED;	// no bursts/timed start
		if (running_) return 0;

		// Activate I/Q first (so the rig is streaming), then spin up the ring.
		if (civ_iq_output(dev_, band_iqmode(band_)) != 0)
			return SOAPY_SDR_STREAM_ERROR;

		if (ftdev_start(dev_, ring_, XFER_COUNT, XFER_SIZE) != 0) {
			civ_iq_off(dev_);
			return SOAPY_SDR_STREAM_ERROR;
		}
		running_ = true;
		return 0;
	}

	int deactivateStream(
		SoapySDR::Stream *,
		const int flags,
		const long long) override
	{
		if (flags != 0) return SOAPY_SDR_NOT_SUPPORTED;
		if (!running_) return 0;
		ftdev_stop(dev_);
		civ_iq_off(dev_);
		running_ = false;
		return 0;
	}

	//
	// Read path — drain the SPSC ring, convert if the app wants CF32.
	//

	int readStream(
		SoapySDR::Stream *,
		void *const *buffs,
		const size_t numElems,
		int &flags,
		long long &timeNs,
		const long timeoutUs) override
	{
		flags = 0;
		timeNs = 0;

		if (ftdev_device_gone(dev_))
			return SOAPY_SDR_STREAM_ERROR;

		const size_t want_bytes = numElems * IQ_BYTES_PER_SAMPLE;

		// Poll the ring with a coarse sleep until data or timeout. The producer
		// is the USB event thread inside ftdev; we are the sole consumer.
		long waited = 0;
		const long step = 200;	// us
		size_t avail;
		while ((avail = ic7760_ring_used(ring_)) == 0) {
			if (!running_) return SOAPY_SDR_TIMEOUT;	// inactive: honour timeout contract
			if (waited >= timeoutUs) return SOAPY_SDR_TIMEOUT;
			usleep_(step);
			waited += step;
		}

		size_t take = avail < want_bytes ? avail : want_bytes;
		take -= take % IQ_BYTES_PER_SAMPLE;	// whole complex samples only
		if (take == 0) return SOAPY_SDR_TIMEOUT;

		if (!fmt_f32_) {
			size_t got = ic7760_ring_read(ring_, static_cast<uint8_t *>(buffs[0]), take);
			return (int)(got / IQ_BYTES_PER_SAMPLE);
		}

		// CF32: read int16 into a scratch staging buffer, scale to [-1,1).
		stage_.resize(take);
		size_t got = ic7760_ring_read(ring_, stage_.data(), take);
		size_t n = got / IQ_BYTES_PER_SAMPLE;	// complex samples
		const int16_t *s = reinterpret_cast<const int16_t *>(stage_.data());
		float *o = static_cast<float *>(buffs[0]);
		for (size_t i = 0; i < n * 2; i++)
			o[i] = (float)s[i] * (1.0f / 32768.0f);
		return (int)n;
	}

	//
	// Sample rate — fixed by the hardware.
	//

	void setSampleRate(const int, const size_t, const double rate) override
	{
		if ((uint32_t)rate != IQ_RATE_SPS)
			SoapySDR::logf(SOAPY_SDR_WARNING,
				"IC-7760 sample rate is fixed at %d S/s; ignoring %g",
				IQ_RATE_SPS, rate);
	}

	double getSampleRate(const int, const size_t) const override
	{
		return (double)IQ_RATE_SPS;
	}

	std::vector<double> listSampleRates(const int, const size_t) const override
	{
		return { (double)IQ_RATE_SPS };
	}

	SoapySDR::RangeList getSampleRateRange(const int, const size_t) const override
	{
		return { SoapySDR::Range((double)IQ_RATE_SPS, (double)IQ_RATE_SPS) };
	}

	//
	// Bandwidth — usable I/Q span is ~1.66 MHz of the 1.92 Msps.
	//

	double getBandwidth(const int, const size_t) const override { return 1660000.0; }

	std::vector<double> listBandwidths(const int, const size_t) const override
	{
		return { 1660000.0 };
	}

	//
	// Frequency — the I/Q centre tracks the rig's operating frequency for the
	// selected band (CI-V command 25). HF/6 m coverage of the IC-7760.
	//

	void setFrequency(
		const int direction,
		const size_t channel,
		const double frequency,
		const SoapySDR::Kwargs &) override
	{
		(void)direction; (void)channel;
		if (civ_set_freq(dev_, band_civ(band_), (uint64_t)(frequency + 0.5)) != 0)
			throw std::runtime_error("civ_set_freq failed");
		center_hz_ = frequency;
	}

	double getFrequency(const int, const size_t) const override
	{
		return center_hz_;
	}

	SoapySDR::RangeList getFrequencyRange(const int, const size_t) const override
	{
		// IC-7760: 1.8 MHz .. 54 MHz (HF + 6 m). Out-of-band tuning is NG'd by
		// the rig; advertise the operable span.
		return { SoapySDR::Range(1800000.0, 54000000.0) };
	}

	std::vector<std::string> listFrequencies(const int, const size_t) const override
	{
		return { "RF" };
	}

	//
	// Antenna — single named element keeps SDRangel happy.
	//

	std::vector<std::string> listAntennas(const int, const size_t) const override
	{
		return { "RX" };
	}

	std::string getAntenna(const int, const size_t) const override { return "RX"; }
	void setAntenna(const int, const size_t, const std::string &) override {}

	//
	// Gain — v1 advertises a single fixed element so format-strict apps
	// (notably SDRangel) see a clean gain model. Real RF gain/atten/preamp
	// (CI-V 14 02 / 11 / 16) is a follow-up; wire it here when added.
	//

	std::vector<std::string> listGains(const int, const size_t) const override
	{
		return { "RF" };
	}

	bool hasGainMode(const int, const size_t) const override { return false; }

	SoapySDR::Range getGainRange(const int, const size_t, const std::string &) const override
	{
		return SoapySDR::Range(0.0, 0.0);
	}

	SoapySDR::Range getGainRange(const int, const size_t) const override
	{
		return SoapySDR::Range(0.0, 0.0);
	}

	void setGain(const int, const size_t, const std::string &, const double) override {}
	void setGain(const int, const size_t, const double) override {}
	double getGain(const int, const size_t, const std::string &) const override { return 0.0; }
	double getGain(const int, const size_t) const override { return 0.0; }

private:
	static void usleep_(long us)
	{
		struct timespec ts;
		ts.tv_sec = us / 1000000;
		ts.tv_nsec = (us % 1000000) * 1000;
		nanosleep(&ts, nullptr);
	}

	struct ftdev *dev_ = nullptr;
	struct ring *ring_ = nullptr;
	std::vector<uint8_t> stage_;	// CF32 staging buffer
	double center_hz_ = IQ_CENTER_DEFAULT_HZ;
	int band_ = 0;			// 0 MAIN, 1 SUB
	bool fmt_f32_ = false;
	bool running_ = false;
};

/***********************************************************************
 * Find
 **********************************************************************/

static SoapySDR::KwargsList findIC7760IQ(const SoapySDR::Kwargs &args)
{
	SoapySDR::KwargsList results;

	// Probe for the bridge by VID:PID without claiming it (cheap libusb scan).
	libusb_context *ctx = nullptr;
	if (libusb_init(&ctx) != 0)
		return results;

	libusb_device **list = nullptr;
	ssize_t n = libusb_get_device_list(ctx, &list);
	for (ssize_t i = 0; i < n; i++) {
		struct libusb_device_descriptor d;
		if (libusb_get_device_descriptor(list[i], &d) != 0) continue;
		if (d.idVendor == IC7760_VID && d.idProduct == IC7760_PID) {
			SoapySDR::Kwargs dev;
			dev["driver"] = IC7760_DRIVER_KEY;
			dev["label"] = "IC-7760 I/Q bridge";
			// Honour an explicit band request from the find args.
			auto it = args.find("band");
			dev["band"] = (it != args.end()) ? it->second : std::string("main");
			results.push_back(dev);
			break;	// single bridge
		}
	}
	if (list) libusb_free_device_list(list, 1);
	libusb_exit(ctx);

	return results;
}

/***********************************************************************
 * Make
 **********************************************************************/

static SoapySDR::Device *makeIC7760IQ(const SoapySDR::Kwargs &args)
{
	return new SoapyIC7760IQ(args);
}

/***********************************************************************
 * Registration
 **********************************************************************/

static SoapySDR::Registry registerIC7760IQ(
	IC7760_DRIVER_KEY, &findIC7760IQ, &makeIC7760IQ, SOAPY_SDR_ABI_VERSION);
