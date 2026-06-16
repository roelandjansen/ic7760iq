// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Roeland (PA3MET)
// SoapyIC7760Net.cpp  --  SoapySDR module: consume the IC-7760 hub over UDP.
//
// The network counterpart of SoapyIC7760IQ. Instead of claiming the rig over
// libusb, this module subscribes to a listen-mode hub (hub -l) and presents the
// received I/Q to any Soapy app (GQRX, SDR++, ...). It owns no device: the hub
// owns the rig, so tuning and band are read-only here — they reflect whatever
// the hub is streaming, carried in every I/Q frame header.
//
// Source: net/src/rxclient.c (C) does the socket, SUBSCRIBE/KEEPALIVE handshake
// and the background receive-into-ring. This C++ shim is a pure ring consumer,
// mirroring SoapyIC7760IQ's read path so a Soapy app behaves identically
// whether fed direct or via the hub.
//
// Device args:  driver=ic7760net,hub=HOST:PORT,token=SECRET
//
// Build: links rxclient + the shared transport framing (iq_frame) + pthread.
// NO libusb, NO rig drivers — a viewer box needs none of that.

#include <SoapySDR/Device.hpp>
#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Logger.hpp>

#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>
#include <stdexcept>

extern "C" {
#include "rxclient.h"
#include "iq_wire.h"   // IQ_RATE_SPS, IQ_BYTES_PER_SAMPLE, IQ_BAND_*
}

//
// Module-wide constants
//

#define NET_DRIVER_KEY  "ic7760net"
#define NET_HW_KEY      "IC-7760-hub"

#define NET_RING_CAP    (1u << 24)   // 16 MiB SPSC ring (~2.2 s of I/Q)
#define NET_DEFAULT_HZ  14260000.0   // shown until the first frame arrives

//
// Discoverability defaults. A SoapySDR module must enumerate on a bare find()
// (no args) or GUI apps like GQRX never list it. So find() always advertises an
// entry, defaulting to a local hub. Override per-device via the hub=/token=
// args, or globally via these environment variables.
//
#define NET_DEFAULT_HUB    "127.0.0.1:9999"
#define NET_ENV_HUB        "IC7760_HUB"
#define NET_ENV_TOKEN      "IC7760_TOKEN"

/***********************************************************************
 * Device class
 **********************************************************************/

class SoapyIC7760Net : public SoapySDR::Device
{
public:
	explicit SoapyIC7760Net(const SoapySDR::Kwargs &args)
	{
		// Resolve hub: explicit hub= arg, else IC7760_HUB env, else default.
		// Likewise token: token= arg, else IC7760_TOKEN env, else empty.
		std::string hub = arg(args, "hub", env(NET_ENV_HUB, NET_DEFAULT_HUB));
		std::string token = arg(args, "token", env(NET_ENV_TOKEN, ""));

		std::string host;
		int port = 0;
		if (!split_hostport(hub, host, port))
			throw std::runtime_error("bad hub address: " + hub);

		client_ = rxclient_new(host.c_str(), port, token.c_str(), NET_RING_CAP);
		if (!client_)
			throw std::runtime_error("rxclient_new failed for hub " + hub);

		hub_ = hub;
		SoapySDR::logf(SOAPY_SDR_INFO,
			"ic7760net: client for hub %s ready", hub.c_str());
	}

	~SoapyIC7760Net(void) override
	{
		if (client_)
			rxclient_delete(client_);
	}

	//
	// Identification
	//

	std::string getDriverKey(void) const override { return NET_DRIVER_KEY; }
	std::string getHardwareKey(void) const override { return NET_HW_KEY; }

	SoapySDR::Kwargs getHardwareInfo(void) const override
	{
		SoapySDR::Kwargs info;
		info["hub"] = hub_;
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
	// Stream formats — wire is CS16; CF32 offered with conversion in readStream.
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
			throw std::runtime_error("ic7760net is RX-only");
		if (!channels.empty() && !(channels.size() == 1 && channels[0] == 0))
			throw std::runtime_error("ic7760net exposes a single channel (0)");

		if (format == SOAPY_SDR_CS16)       fmt_f32_ = false;
		else if (format == SOAPY_SDR_CF32)  fmt_f32_ = true;
		else throw std::runtime_error("unsupported format: " + format);

		return reinterpret_cast<SoapySDR::Stream *>(this);
	}

	void closeStream(SoapySDR::Stream *) override
	{
		if (running_) deactivateStream(nullptr, 0, 0);
	}

	size_t getStreamMTU(SoapySDR::Stream *) const override
	{
		// One UDP frame's worth of complex samples.
		return IQ_SAMPLES_PER_FRAME;
	}

	int activateStream(
		SoapySDR::Stream *,
		const int flags,
		const long long,
		const size_t) override
	{
		if (flags != 0) return SOAPY_SDR_NOT_SUPPORTED; // no bursts/timed start
		if (running_) return 0;

		if (rxclient_start(client_) != 0)
			return SOAPY_SDR_STREAM_ERROR;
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
		rxclient_stop(client_);
		running_ = false;
		return 0;
	}

	//
	// Read path — drain the client ring, convert to CF32 if requested.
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

		const size_t want_bytes = numElems * IQ_BYTES_PER_SAMPLE;

		// Poll the ring until data or timeout, same coarse-sleep model as the
		// direct module. The producer is the rxclient background thread.
		long waited = 0;
		const long step = 200; // us
		size_t avail;
		while ((avail = rxclient_used(client_)) == 0) {
			if (!running_) return SOAPY_SDR_TIMEOUT;
			if (waited >= timeoutUs) return SOAPY_SDR_TIMEOUT;
			usleep_(step);
			waited += step;
		}

		size_t take = avail < want_bytes ? avail : want_bytes;
		take -= take % IQ_BYTES_PER_SAMPLE; // whole complex samples only
		if (take == 0) return SOAPY_SDR_TIMEOUT;

		if (!fmt_f32_) {
			size_t got = rxclient_read(client_,
				static_cast<uint8_t *>(buffs[0]), take);
			return (int)(got / IQ_BYTES_PER_SAMPLE);
		}

		stage_.resize(take);
		size_t got = rxclient_read(client_, stage_.data(), take);
		size_t n = got / IQ_BYTES_PER_SAMPLE;
		const int16_t *s = reinterpret_cast<const int16_t *>(stage_.data());
		float *o = static_cast<float *>(buffs[0]);
		for (size_t i = 0; i < n * 2; i++)
			o[i] = (float)s[i] * (1.0f / 32768.0f);
		return (int)n;
	}

	//
	// Sample rate — fixed; value comes from the hub's frames once connected.
	//

	void setSampleRate(const int, const size_t, const double) override
	{
		SoapySDR::log(SOAPY_SDR_WARNING,
			"ic7760net: sample rate is fixed by the hub; ignoring");
	}

	double getSampleRate(const int, const size_t) const override
	{
		uint32_t r = client_ ? rxclient_rate(client_) : 0;
		return r ? (double)r : (double)IQ_RATE_SPS;
	}

	std::vector<double> listSampleRates(const int, const size_t) const override
	{
		return { getSampleRate(0, 0) };
	}

	SoapySDR::RangeList getSampleRateRange(const int, const size_t) const override
	{
		double r = getSampleRate(0, 0);
		return { SoapySDR::Range(r, r) };
	}

	double getBandwidth(const int, const size_t) const override { return 1660000.0; }

	std::vector<double> listBandwidths(const int, const size_t) const override
	{
		return { 1660000.0 };
	}

	//
	// Frequency — READ-ONLY. The hub owns the rig; tuning happens there. We
	// report the centre carried in the latest I/Q frame so the app labels its
	// waterfall correctly, and ignore tuning requests with a warning.
	//

	void setFrequency(
		const int, const size_t, const double, const SoapySDR::Kwargs &) override
	{
		SoapySDR::log(SOAPY_SDR_WARNING,
			"ic7760net: tuning is owned by the hub; set frequency on the rig");
	}

	double getFrequency(const int, const size_t) const override
	{
		uint32_t c = client_ ? rxclient_center(client_) : 0;
		return c ? (double)c : NET_DEFAULT_HZ;
	}

	SoapySDR::RangeList getFrequencyRange(const int, const size_t) const override
	{
		return { SoapySDR::Range(1800000.0, 54000000.0) };
	}

	std::vector<std::string> listFrequencies(const int, const size_t) const override
	{
		return { "RF" };
	}

	//
	// Antenna / gain — minimal fixed model, mirroring the direct module so
	// format-strict apps stay happy.
	//

	std::vector<std::string> listAntennas(const int, const size_t) const override
	{
		return { "RX" };
	}

	std::string getAntenna(const int, const size_t) const override { return "RX"; }
	void setAntenna(const int, const size_t, const std::string &) override {}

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

	static std::string arg(const SoapySDR::Kwargs &a,
	                       const std::string &k, const std::string &def)
	{
		auto it = a.find(k);
		return it != a.end() ? it->second : def;
	}

	static std::string env(const char *name, const std::string &def)
	{
		const char *v = getenv(name);
		return v ? std::string(v) : def;
	}

	static bool split_hostport(const std::string &hp, std::string &host, int &port)
	{
		auto colon = hp.rfind(':');
		if (colon == std::string::npos) return false;
		host = hp.substr(0, colon);
		try {
			port = std::stoi(hp.substr(colon + 1));
		} catch (...) {
			return false;
		}
		return port > 0 && port <= 65535 && !host.empty();
	}

	struct rxclient *client_ = nullptr;
	std::string hub_;
	std::vector<uint8_t> stage_; // CF32 staging
	bool fmt_f32_ = false;
	bool running_ = false;
};

/***********************************************************************
 * Find — no network probe; advertise an entry when hub= is supplied.
 **********************************************************************/

static SoapySDR::KwargsList findIC7760Net(const SoapySDR::Kwargs &args)
{
	SoapySDR::KwargsList results;

	// Resolve the hub the same way the constructor does: explicit arg, then
	// env, then built-in default. Always advertise one entry so GUI apps that
	// enumerate with no args (GQRX, SDR++) list the device. No network probe is
	// performed here — the entry is advertised whether or not the hub is up;
	// connection happens at activateStream.
	auto find_arg = [&](const char *k, const char *envk, const char *def) {
		auto it = args.find(k);
		if (it != args.end())
			return it->second;
		const char *e = getenv(envk);
		return std::string(e ? e : def);
	};

	std::string hub = find_arg("hub", NET_ENV_HUB, NET_DEFAULT_HUB);
	std::string token = find_arg("token", NET_ENV_TOKEN, "");

	SoapySDR::Kwargs dev;
	dev["driver"] = NET_DRIVER_KEY;
	dev["label"] = "IC-7760 hub @ " + hub;
	dev["hub"] = hub;
	if (!token.empty())
		dev["token"] = token;
	results.push_back(dev);

	return results;
}

/***********************************************************************
 * Make
 **********************************************************************/

static SoapySDR::Device *makeIC7760Net(const SoapySDR::Kwargs &args)
{
	return new SoapyIC7760Net(args);
}

/***********************************************************************
 * Registration
 **********************************************************************/

static SoapySDR::Registry registerIC7760Net(
	NET_DRIVER_KEY, &findIC7760Net, &makeIC7760Net, SOAPY_SDR_ABI_VERSION);
