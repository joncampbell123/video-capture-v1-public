/* PulseAudio support for videocap and capture_v4l, see pulse_audio.h */
#include "pulse_audio.h"

#include <string.h>
#include <stdlib.h>

#ifdef HAVE_PULSEAUDIO
#include <pthread.h>
#include <time.h>
#include <algorithm>
#include <pulse/pulseaudio.h>
#include <pulse/simple.h>
#include <pulse/error.h>
#endif

namespace pulseaudio {

static const char client_name[] = "videocap";

bool is_pulse_name(const std::string &name) {
	return name.compare(0,sizeof(prefix) - 1,prefix) == 0;
}

std::string device_of(const std::string &name) {
	std::string d = is_pulse_name(name) ? name.substr(sizeof(prefix) - 1) : name;
	if (d == "default") d.clear();
	return d;
}

#ifdef HAVE_PULSEAUDIO

bool available() {
	return true;
}

/* ------------------------------------------------------------------------------
 * Device list: a private main loop, run until the list arrives or the time is up
 * ------------------------------------------------------------------------------ */
struct ListState {
	bool			sources = true;
	bool			done = false;
	bool			failed = false;
	std::vector<Device>	*out = NULL;
};

static void list_fill(Device &d,const char *name,const char *desc,pa_proplist *pl) {
	d.name = name ? name : "";
	d.description = desc ? desc : "";
	const char *card = pl ? pa_proplist_gets(pl,"alsa.card") : NULL;
	d.alsa_card = (card != NULL && *card != 0) ? atoi(card) : -1;
}

static void source_cb(pa_context *c,const pa_source_info *i,int eol,void *ud) {
	ListState *s = (ListState*)ud;
	(void)c;
	if (eol != 0) { s->done = true; return; }
	if (i == NULL) return;
	Device d;
	list_fill(d,i->name,i->description,i->proplist);
	d.is_monitor = (i->monitor_of_sink != PA_INVALID_INDEX);
	s->out->push_back(d);
}

static void sink_cb(pa_context *c,const pa_sink_info *i,int eol,void *ud) {
	ListState *s = (ListState*)ud;
	(void)c;
	if (eol != 0) { s->done = true; return; }
	if (i == NULL) return;
	Device d;
	list_fill(d,i->name,i->description,i->proplist);
	s->out->push_back(d);
}

static void list_state_cb(pa_context *c,void *ud) {
	ListState *s = (ListState*)ud;
	switch (pa_context_get_state(c)) {
		case PA_CONTEXT_READY: {
			pa_operation *o = s->sources ?
				pa_context_get_source_info_list(c,source_cb,s) :
				pa_context_get_sink_info_list(c,sink_cb,s);
			if (o != NULL) pa_operation_unref(o);
			else s->failed = true;
			break; }
		case PA_CONTEXT_FAILED:
		case PA_CONTEXT_TERMINATED:
			s->failed = true;
			break;
		default:
			break;
	}
}

static double mono_ms() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC,&ts);
	return ((double)ts.tv_sec * 1000.0) + ((double)ts.tv_nsec / 1000000.0);
}

bool list_devices(bool sources,std::vector<Device> &out,int timeout_ms) {
	ListState s;
	s.sources = sources;
	s.out = &out;
	out.clear();

	pa_mainloop *ml = pa_mainloop_new();
	if (ml == NULL) return false;
	pa_context *ctx = pa_context_new(pa_mainloop_get_api(ml),client_name);
	if (ctx == NULL) { pa_mainloop_free(ml); return false; }
	pa_context_set_state_callback(ctx,list_state_cb,&s);

	/* PA_CONTEXT_NOAUTOSPAWN: listing devices must not start a sound server */
	if (pa_context_connect(ctx,NULL,PA_CONTEXT_NOAUTOSPAWN,NULL) < 0)
		s.failed = true;

	const double end = mono_ms() + timeout_ms;
	while (!s.done && !s.failed) {
		const double left = end - mono_ms();
		if (left <= 0) { s.failed = true; break; }
		if (pa_mainloop_prepare(ml,(int)(left * 1000.0)) < 0) { s.failed = true; break; }
		if (pa_mainloop_poll(ml) < 0) { s.failed = true; break; }
		if (pa_mainloop_dispatch(ml) < 0) { s.failed = true; break; }
	}

	pa_context_disconnect(ctx);
	pa_context_unref(ctx);
	pa_mainloop_free(ml);

	if (!s.done) out.clear();
	return s.done;
}

bool server_running(int timeout_ms) {
	std::vector<Device> list;
	return list_devices(false,list,timeout_ms);
}

std::string source_for_alsa_card(int alsa_card,int timeout_ms) {
	std::vector<Device> list;
	if (alsa_card < 0 || !list_devices(true,list,timeout_ms)) return std::string();
	for (auto &d : list)
		if (!d.is_monitor && d.alsa_card == alsa_card) return d.name;
	return std::string();
}

/* ------------------------------------------------------------------------------
 * Capture
 * ------------------------------------------------------------------------------ */
struct Capture::Impl {
	pa_simple		*pa = NULL;
	pthread_t		thread;
	bool			thread_running = false;
	volatile bool		quit = false;

	pthread_mutex_t		mutex = PTHREAD_MUTEX_INITIALIZER;
	unsigned int		channels = 2;
	unsigned int		rate = 48000;
	size_t			chunk_frames = 0;	/* frames per pa_simple_read */
	std::vector<int16_t>	ring;
	size_t			ring_frames = 0;
	size_t			head = 0,fill = 0;
	unsigned long long	overrun = 0;
	size_t			latency = 0;
	bool			failed = false;
	std::string		error;

	static void *thread_proc(void *arg);
};

void *Capture::Impl::thread_proc(void *arg) {
	Impl *p = (Impl*)arg;
	std::vector<int16_t> tmp(p->chunk_frames * p->channels);
	const size_t bytes = tmp.size() * sizeof(int16_t);

	while (!p->quit) {
		int e = 0;
		if (pa_simple_read(p->pa,tmp.data(),bytes,&e) < 0) {
			pthread_mutex_lock(&p->mutex);
			p->failed = true;
			p->error = pa_strerror(e);
			pthread_mutex_unlock(&p->mutex);
			break;
		}
		pa_usec_t lat = pa_simple_get_latency(p->pa,&e);

		pthread_mutex_lock(&p->mutex);
		const int16_t *src = tmp.data();
		size_t n = p->chunk_frames;
		for (size_t i=0;i < n;i++) {
			memcpy(&p->ring[p->head * p->channels],src + (i * p->channels),sizeof(int16_t) * p->channels);
			if (++p->head == p->ring_frames) p->head = 0;
		}
		p->fill += n;
		if (p->fill > p->ring_frames) {	/* the reader fell behind: the oldest were overwritten */
			p->overrun += p->fill - p->ring_frames;
			p->fill = p->ring_frames;
		}
		if (lat != (pa_usec_t)-1)
			p->latency = (size_t)(((unsigned long long)lat * p->rate) / 1000000ull);
		pthread_mutex_unlock(&p->mutex);
	}
	return NULL;
}

Capture::Capture() : p(new Impl) { }
Capture::~Capture() { close(); delete p; }

bool Capture::is_open() const { return p->pa != NULL; }

bool Capture::open(const std::string &device,unsigned int rate,unsigned int channels,std::string &err) {
	close();

	/* never start a sound server: no PulseAudio running is an error here */
	if (!server_running()) {
		err = "PulseAudio is not running";
		return false;
	}

	pa_sample_spec ss;
	ss.format = PA_SAMPLE_S16LE;
	ss.rate = rate;
	ss.channels = (uint8_t)channels;

	p->rate = rate;
	p->channels = channels;
	p->chunk_frames = std::max(1u,rate / 100);	/* 10 ms */
	p->ring_frames = rate;				/* 1 second */
	p->ring.assign(p->ring_frames * channels,0);
	p->head = p->fill = 0;
	p->overrun = 0;
	p->latency = 0;
	p->failed = false;
	p->error.clear();
	p->quit = false;

	/* small fragments: the server hands over audio every 10 ms */
	pa_buffer_attr ba;
	ba.maxlength = (uint32_t)-1;
	ba.tlength = (uint32_t)-1;
	ba.prebuf = (uint32_t)-1;
	ba.minreq = (uint32_t)-1;
	ba.fragsize = (uint32_t)(p->chunk_frames * channels * sizeof(int16_t));

	int e = 0;
	p->pa = pa_simple_new(NULL,client_name,PA_STREAM_RECORD,device.empty() ? NULL : device.c_str(),
		"Video capture",&ss,NULL,&ba,&e);
	if (p->pa == NULL) {
		err = pa_strerror(e);
		return false;
	}

	if (pthread_create(&p->thread,NULL,Impl::thread_proc,p) != 0) {
		err = "cannot start the capture thread";
		pa_simple_free(p->pa);
		p->pa = NULL;
		return false;
	}
	p->thread_running = true;
	return true;
}

void Capture::close() {
	if (p->thread_running) {
		p->quit = true;		/* the thread notices after its current 10 ms read */
		pthread_join(p->thread,NULL);
		p->thread_running = false;
	}
	if (p->pa != NULL) {
		pa_simple_free(p->pa);
		p->pa = NULL;
	}
	p->head = p->fill = 0;
}

size_t Capture::avail() {
	pthread_mutex_lock(&p->mutex);
	size_t r = p->fill;
	pthread_mutex_unlock(&p->mutex);
	return r;
}

size_t Capture::read(int16_t *buf,size_t max_frames) {
	pthread_mutex_lock(&p->mutex);
	size_t n = std::min(max_frames,p->fill);
	size_t tail = (p->head + p->ring_frames - p->fill) % std::max<size_t>(p->ring_frames,1);
	for (size_t i=0;i < n;i++) {
		memcpy(buf + (i * p->channels),&p->ring[tail * p->channels],sizeof(int16_t) * p->channels);
		if (++tail == p->ring_frames) tail = 0;
	}
	p->fill -= n;
	pthread_mutex_unlock(&p->mutex);
	return n;
}

size_t Capture::latency_frames() {
	pthread_mutex_lock(&p->mutex);
	size_t r = p->latency;
	pthread_mutex_unlock(&p->mutex);
	return r;
}

unsigned long long Capture::overrun_frames() {
	pthread_mutex_lock(&p->mutex);
	unsigned long long r = p->overrun;
	pthread_mutex_unlock(&p->mutex);
	return r;
}

bool Capture::failed() {
	pthread_mutex_lock(&p->mutex);
	bool r = p->failed;
	pthread_mutex_unlock(&p->mutex);
	return r;
}

std::string Capture::error() {
	pthread_mutex_lock(&p->mutex);
	std::string r = p->error;
	pthread_mutex_unlock(&p->mutex);
	return r;
}

/* ------------------------------------------------------------------------------
 * Playback
 * ------------------------------------------------------------------------------ */
struct Playback::Impl {
	pa_simple		*pa = NULL;
	size_t			frame_bytes = 4;
};

Playback::Playback() : p(new Impl) { }
Playback::~Playback() { close(); delete p; }

bool Playback::open(const std::string &device,unsigned int rate,unsigned int channels,unsigned int buffer_ms,std::string &err) {
	close();

	/* never start a sound server: no PulseAudio running is an error here */
	if (!server_running()) {
		err = "PulseAudio is not running";
		return false;
	}

	pa_sample_spec ss;
	ss.format = PA_SAMPLE_S16LE;
	ss.rate = rate;
	ss.channels = (uint8_t)channels;

	/* target latency buffer_ms; start playing once a quarter of it is queued */
	const uint32_t frame = channels * sizeof(int16_t);
	const uint32_t tl = (uint32_t)(((unsigned long long)rate * buffer_ms) / 1000ull) * frame;
	pa_buffer_attr ba;
	ba.maxlength = (uint32_t)-1;
	ba.tlength = tl;
	ba.prebuf = std::max(frame,(tl / 4) / frame * frame);
	ba.minreq = (uint32_t)-1;
	ba.fragsize = (uint32_t)-1;

	p->frame_bytes = frame;

	int e = 0;
	p->pa = pa_simple_new(NULL,client_name,PA_STREAM_PLAYBACK,device.empty() ? NULL : device.c_str(),
		"Capture monitor",&ss,NULL,&ba,&e);
	if (p->pa == NULL) {
		err = pa_strerror(e);
		return false;
	}
	return true;
}

void Playback::close() {
	if (p->pa != NULL) {
		int e = 0;
		pa_simple_flush(p->pa,&e);
		pa_simple_free(p->pa);
		p->pa = NULL;
	}
}

bool Playback::write(const int16_t *buf,size_t frames,std::string &err) {
	if (p->pa == NULL) { err = "not open"; return false; }
	int e = 0;
	if (pa_simple_write(p->pa,buf,frames * p->frame_bytes,&e) < 0) {
		err = pa_strerror(e);
		return false;
	}
	return true;
}

#else /* !HAVE_PULSEAUDIO */

bool available() { return false; }
bool list_devices(bool,std::vector<Device> &out,int) { out.clear(); return false; }
bool server_running(int) { return false; }
std::string source_for_alsa_card(int,int) { return std::string(); }

struct Capture::Impl { };
Capture::Capture() : p(NULL) { }
Capture::~Capture() { }
bool Capture::open(const std::string&,unsigned int,unsigned int,std::string &err) { err = "built without PulseAudio support"; return false; }
void Capture::close() { }
bool Capture::is_open() const { return false; }
size_t Capture::avail() { return 0; }
size_t Capture::read(int16_t*,size_t) { return 0; }
size_t Capture::latency_frames() { return 0; }
unsigned long long Capture::overrun_frames() { return 0; }
bool Capture::failed() { return true; }
std::string Capture::error() { return "built without PulseAudio support"; }

struct Playback::Impl { };
Playback::Playback() : p(NULL) { }
Playback::~Playback() { }
bool Playback::open(const std::string&,unsigned int,unsigned int,unsigned int,std::string &err) { err = "built without PulseAudio support"; return false; }
void Playback::close() { }
bool Playback::write(const int16_t*,size_t,std::string &err) { err = "built without PulseAudio support"; return false; }

#endif /* HAVE_PULSEAUDIO */

} /* namespace pulseaudio */
