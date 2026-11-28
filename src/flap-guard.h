// Reconnect flap guard for Aitum Multistream outputs.
//
// libobs reconnects a dropped RTMP output on its own (default: up to 20 retries
// with exponential backoff) BUT it resets the retry counter every time a
// connection succeeds. An ingest that accepts the handshake and then closes
// the socket a second later (X/pscp.tv did this on 2026-09-05) therefore loops
// forever: connect, drop, "Reconnecting in 2.00 seconds..", connect, drop...
// Every cycle tears down and rebuilds the output's NVENC encoder, and on this
// build each rebuild leaks its CUDA surfaces -- 82 cycles in six minutes ate
// ~8 GB of VRAM and pushed the whole card into out-of-memory.
//
// The guard installs libobs' reconnect callback on every Aitum output and
// refuses the reconnect once an output has dropped FLAP_MAX_DROPS times inside
// FLAP_WINDOW. Refusing makes libobs stop the output with
// OBS_OUTPUT_DISCONNECTED, which Aitum's own "stop" handler turns into an
// unchecked button, so the UI stays truthful. Healthy outputs never come near
// the limit; a single mid-stream drop still reconnects as before.
#pragma once

#include <obs.h>

#include <QObject>
#include <QTimer>

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

class AitumFlapGuard final : public QObject {
public:
	explicit AitumFlapGuard(QObject *parent = nullptr);
	~AitumFlapGuard() override;

	void start();
	void stop();

private:
	struct GuardedOutput {
		obs_weak_output_t *weak = nullptr;
		std::string name;
		std::mutex mu;
		std::deque<uint64_t> dropsNs;
	};

	void scan();
	static bool enumOutput(void *param, obs_output_t *output);
	static bool reconnectCb(void *data, obs_output_t *output, int code);

	QTimer scanTimer_;
	std::unordered_map<obs_output_t *, std::unique_ptr<GuardedOutput>> guarded_;
};
