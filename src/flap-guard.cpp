#include "flap-guard.h"

#include <plugin-support.h>
#include <util/platform.h>

#include <cstring>

namespace {

// Output names Aitum Multistream creates: "aitum_multi_output_<Name>".
constexpr const char kAitumOutputPrefix[] = "aitum_multi_output_";

// Trip after this many drops inside the window. With libobs' default backoff
// (2s, 4s, 8s, ...) a dead ingest that never accepts the handshake already
// stops after 20 tries; this catches the accept-then-drop case that resets
// that counter every time.
constexpr size_t kFlapMaxDrops = 5;
constexpr uint64_t kFlapWindowNs = 60ull * 1000ull * 1000ull * 1000ull; // 60 s

// How often to look for newly created Aitum outputs. Aitum creates a fresh
// output object on every "go live" click and releases it on stop, so the
// guard has to re-attach each time.
constexpr int kScanIntervalMs = 2000;

bool hasPrefix(const char *s, const char *prefix)
{
	return s && std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

} // namespace

AitumFlapGuard::AitumFlapGuard(QObject *parent) : QObject(parent)
{
	scanTimer_.setInterval(kScanIntervalMs);
	connect(&scanTimer_, &QTimer::timeout, this, [this] { scan(); });
}

AitumFlapGuard::~AitumFlapGuard()
{
	stop();
}

void AitumFlapGuard::start()
{
	scan();
	scanTimer_.start();
	obs_log(LOG_INFO, "Live Gate flap guard armed: an Aitum output that drops %zu times in %llu s stops instead of reconnecting",
		kFlapMaxDrops, (unsigned long long)(kFlapWindowNs / 1000000000ull));
}

void AitumFlapGuard::stop()
{
	scanTimer_.stop();
	for (auto &kv : guarded_) {
		auto &entry = kv.second;
		if (obs_output_t *output = obs_weak_output_get_output(entry->weak)) {
			obs_output_set_reconnect_callback(output, nullptr, nullptr);
			obs_output_release(output);
		}
		obs_weak_output_release(entry->weak);
	}
	guarded_.clear();
}

void AitumFlapGuard::scan()
{
	// Drop entries whose output has been destroyed. Doing this BEFORE the
	// enumeration also handles libobs handing a new output the same address
	// as a destroyed one: the stale entry is gone, so the new output gets a
	// fresh callback instead of being mistaken for an already-guarded one.
	for (auto it = guarded_.begin(); it != guarded_.end();) {
		obs_output_t *live = obs_weak_output_get_output(it->second->weak);
		if (!live) {
			obs_weak_output_release(it->second->weak);
			it = guarded_.erase(it);
			continue;
		}
		obs_output_release(live);
		++it;
	}

	obs_enum_outputs(&AitumFlapGuard::enumOutput, this);
}

bool AitumFlapGuard::enumOutput(void *param, obs_output_t *output)
{
	auto *self = static_cast<AitumFlapGuard *>(param);
	const char *name = obs_output_get_name(output);
	if (!hasPrefix(name, kAitumOutputPrefix))
		return true;
	if (self->guarded_.count(output))
		return true;

	auto entry = std::make_unique<GuardedOutput>();
	entry->weak = obs_output_get_weak_output(output);
	entry->name = name;
	obs_output_set_reconnect_callback(output, &AitumFlapGuard::reconnectCb, entry.get());
	obs_log(LOG_INFO, "Live Gate flap guard watching '%s'", name);
	self->guarded_.emplace(output, std::move(entry));
	return true;
}

// Called by libobs on the output's own thread each time it decides whether to
// reconnect. Touches only this entry's state, never the map.
bool AitumFlapGuard::reconnectCb(void *data, obs_output_t *output, int code)
{
	auto *entry = static_cast<GuardedOutput *>(data);
	if (!entry)
		return true;

	const uint64_t now = os_gettime_ns();
	size_t drops = 0;
	{
		std::lock_guard<std::mutex> lock(entry->mu);
		while (!entry->dropsNs.empty() && now - entry->dropsNs.front() > kFlapWindowNs)
			entry->dropsNs.pop_front();
		entry->dropsNs.push_back(now);
		drops = entry->dropsNs.size();
		if (drops >= kFlapMaxDrops)
			entry->dropsNs.clear();
	}

	const char *name = obs_output_get_name(output);
	if (drops >= kFlapMaxDrops) {
		obs_log(LOG_WARNING,
			"Live Gate flap guard: '%s' dropped %zu times in %llu s (last stop code %d); stopping it instead of reconnecting again. Each reconnect rebuilds its encoder -- check the platform's ingest/stream key, then start it again from the Aitum dock.",
			name ? name : entry->name.c_str(), drops, (unsigned long long)(kFlapWindowNs / 1000000000ull), code);
		return false;
	}

	obs_log(LOG_INFO, "Live Gate flap guard: '%s' drop %zu/%zu in window (stop code %d); allowing reconnect",
		name ? name : entry->name.c_str(), drops, kFlapMaxDrops, code);
	return true;
}
