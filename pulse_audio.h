/* PulseAudio support for videocap and capture_v4l (capture and audio monitoring).
 *
 * Device names: a name starting with "pulse:" is a PulseAudio device, anything else is an
 * ALSA device name as before.
 *   pulse:default		the PulseAudio server's default source (capture) or sink (monitor)
 *   pulse:capture-card	capture only: the PulseAudio source of the capture card's own sound
 *				device (capture_v4l finds the ALSA card through sysfs)
 *   pulse:<name>		a source or sink by its PulseAudio name (pactl list short sources)
 *
 * PipeWire's PulseAudio server (pipewire-pulse) works the same way.
 *
 * Without libpulse (configure --without-pulseaudio, or libpulse-dev missing) HAVE_PULSEAUDIO
 * is not defined: the functions below still exist, list nothing and fail to open.
 *
 * Nothing here starts a sound server (no autospawn). With no server running the lists are
 * empty, so only ALSA devices are offered, and opening a "pulse:" device fails with
 * "PulseAudio is not running". */
#ifndef PULSE_AUDIO_H
#define PULSE_AUDIO_H

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace pulseaudio {

static const char prefix[] = "pulse:";

/* the name is a PulseAudio device ("pulse:..."), not ALSA */
bool is_pulse_name(const std::string &name);

/* the PulseAudio device name without "pulse:"; "" means the server default */
std::string device_of(const std::string &name);

/* built with PulseAudio support */
bool available();

struct Device {
	std::string	name;		/* PulseAudio name, without "pulse:" */
	std::string	description;	/* human readable */
	bool		is_monitor = false; /* source that records a sink's output */
	int		alsa_card = -1;	/* ALSA card number behind it (alsa.card), -1 if none */
};

/* List sources (capture) or sinks (playback). False if the server cannot be reached
 * within timeout_ms (no PulseAudio running) or there is no PulseAudio support. */
bool list_devices(bool sources,std::vector<Device> &out,int timeout_ms = 1500);

/* a PulseAudio (or pipewire-pulse) server answers; never starts one */
bool server_running(int timeout_ms = 1500);

/* the source recording from ALSA card alsa_card (not a monitor source), "" if none */
std::string source_for_alsa_card(int alsa_card,int timeout_ms = 1500);

/* ------------------------------------------------------------------------------
 * Capture. A thread reads from the server (blocking) into a ring buffer; the capture
 * loop polls it like a non-blocking ALSA device and never waits for the server.
 * ------------------------------------------------------------------------------ */
class Capture {
public:
	Capture();
	~Capture();

	/* device: PulseAudio source name, "" for the default. S16LE interleaved.
	 * On failure returns false and err says why. */
	bool open(const std::string &device,unsigned int rate,unsigned int channels,std::string &err);
	void close();
	bool is_open() const;

	size_t avail();				/* frames waiting in the ring */
	size_t read(int16_t *buf,size_t max_frames);	/* take up to max_frames, never blocks */
	size_t latency_frames();		/* frames still inside the server, last known */

	unsigned long long overrun_frames();	/* frames lost because the ring was full */
	bool failed();				/* the server connection broke */
	std::string error();			/* why, once failed() */

	struct Impl;
private:
	Impl *p;
	Capture(const Capture&) = delete;
	Capture &operator=(const Capture&) = delete;
};

/* ------------------------------------------------------------------------------
 * Playback (audio monitor). write() blocks, paced by the server; call it from the
 * monitor thread only.
 * ------------------------------------------------------------------------------ */
class Playback {
public:
	Playback();
	~Playback();

	/* device: sink name, "" for the default. buffer_ms: target latency. */
	bool open(const std::string &device,unsigned int rate,unsigned int channels,unsigned int buffer_ms,std::string &err);
	void close();				/* drops what is still queued */
	bool write(const int16_t *buf,size_t frames,std::string &err);	/* the server plays silence on an underrun */

	struct Impl;
private:
	Impl *p;
	Playback(const Playback&) = delete;
	Playback &operator=(const Playback&) = delete;
};

} /* namespace pulseaudio */

#endif /* PULSE_AUDIO_H */
