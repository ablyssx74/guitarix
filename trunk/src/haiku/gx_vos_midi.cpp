// V\OS MIDI input for Guitarix: the class of gx_haiku_midi.h as an ALSA sequencer client, as Linux programs do it. It works on
// every V\OS, picks up hardware that is plugged in later, and V's MIDI kit lists the port from its patched version on.
#include "gx_haiku_midi.h"

#include <alsa/asoundlib.h>

#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static snd_seq_t* sSeq = NULL;
static snd_midi_event_t* sDecoder = NULL;
static int sIn = -1, sWatch = -1;
static pthread_t sThread;
static std::atomic<bool> sQuit(false);


// connects a port to our input if it is MIDI hardware that can be read
static void
ConnectIfHardware(int client, int port)
{
	snd_seq_port_info_t* info;
	snd_seq_port_info_alloca(&info);
	if (client == snd_seq_client_id(sSeq) || snd_seq_get_any_port_info(sSeq, client, port, info) < 0)
		return;

	const unsigned int readable = SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ;
	unsigned int caps = snd_seq_port_info_get_capability(info);
	if ((caps & readable) != readable || (caps & SND_SEQ_PORT_CAP_NO_EXPORT) != 0
		|| (snd_seq_port_info_get_type(info) & SND_SEQ_PORT_TYPE_HARDWARE) == 0)
		return;

	if (snd_seq_connect_from(sSeq, sIn, client, port) == 0)
		printf("[Guitarix] MIDI input connected: %s\n", snd_seq_port_info_get_name(info));
}


static void
ConnectAllHardware()
{
	snd_seq_client_info_t* client;
	snd_seq_port_info_t* port;
	snd_seq_client_info_alloca(&client);
	snd_seq_port_info_alloca(&port);

	snd_seq_client_info_set_client(client, -1);
	while (snd_seq_query_next_client(sSeq, client) == 0) {
		int id = snd_seq_client_info_get_client(client);
		snd_seq_port_info_set_client(port, id);
		snd_seq_port_info_set_port(port, -1);
		while (snd_seq_query_next_port(sSeq, port) == 0)
			ConnectIfHardware(id, snd_seq_port_info_get_port(port));
	}
}


// GX_HAIKU_MIDI=off leaves all connecting to a patchbay or aconnect
static bool sAutoConnect = true;


static void*
ReadThread(void* cookie)
{
	GxHaikuMidi* owner = static_cast<GxHaikuMidi*>(cookie);
	int count = snd_seq_poll_descriptors_count(sSeq, POLLIN);
	struct pollfd* fds = (struct pollfd*)alloca(count * sizeof(struct pollfd));
	snd_seq_poll_descriptors(sSeq, fds, count, POLLIN);

	while (!sQuit) {
		if (poll(fds, count, 200) <= 0)
			continue;

		snd_seq_event_t* event = NULL;
		while (!sQuit && snd_seq_event_input(sSeq, &event) >= 0 && event != NULL) {
			if (event->dest.port == sWatch) {
				if (event->type == SND_SEQ_EVENT_PORT_START && sAutoConnect)
					ConnectIfHardware(event->data.addr.client, event->data.addr.port);
				continue;
			}
			// system exclusive is longer than this and is skipped
			unsigned char data[16];
			long length = snd_midi_event_decode(sDecoder, data, sizeof(data), event);
			if (length > 0 && length <= 3 && data[0] != 0xf0)
				owner->Push(data, length);
		}
	}
	return NULL;
}


GxHaikuMidi::GxHaikuMidi()
	:
	fInput(NULL),
	fWatcher(NULL),
	fAutoConnect(true),
	fRead(0),
	fWrite(0),
	fReceived(0)
{
}


GxHaikuMidi::~GxHaikuMidi()
{
	Stop();
}


static void
Close()
{
	if (sDecoder != NULL)
		snd_midi_event_free(sDecoder);
	if (sSeq != NULL)
		snd_seq_close(sSeq);
	sDecoder = NULL;
	sSeq = NULL;
}


status_t
GxHaikuMidi::Start()
{
	if (sSeq != NULL)
		return B_OK;
	const char* mode = getenv("GX_HAIKU_MIDI");
	sAutoConnect = !(mode != NULL && strcmp(mode, "off") == 0);

	if (snd_seq_open(&sSeq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0) {
		sSeq = NULL;
		fprintf(stderr, "[Guitarix] no ALSA sequencer: MIDI is off\n");
		return B_ERROR;
	}
	snd_seq_set_client_name(sSeq, "Guitarix");
	sIn = snd_seq_create_simple_port(sSeq, "Guitarix IN", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
		SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
	// a private port that hears of new ones
	sWatch = snd_seq_create_simple_port(sSeq, "watch", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_NO_EXPORT,
		SND_SEQ_PORT_TYPE_APPLICATION);
	if (sIn < 0 || sWatch < 0 || snd_midi_event_new(256, &sDecoder) < 0) {
		Close();
		return B_ERROR;
	}
	snd_midi_event_no_status(sDecoder, 1);	// every message carries its status byte

	snd_seq_connect_from(sSeq, sWatch, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
	if (sAutoConnect)
		ConnectAllHardware();

	sQuit = false;
	if (pthread_create(&sThread, NULL, ReadThread, this) != 0) {
		Close();
		return B_ERROR;
	}
	return B_OK;
}


void
GxHaikuMidi::Stop()
{
	if (sSeq == NULL)
		return;
	sQuit = true;
	pthread_join(sThread, NULL);
	Close();
}


void
GxHaikuMidi::Push(const uint8_t* data, size_t length)
{
	if (length == 0 || length > 3)
		return;
	uint32_t w = fWrite.load(std::memory_order_relaxed);
	if (w - fRead.load(std::memory_order_acquire) >= kSize)
		return;				// the audio thread is not keeping up: drop
	GxMidiEvent& e = fQueue[w & (kSize - 1)];
	e.size = (uint8_t)length;
	memset(e.data, 0, sizeof(e.data));
	memcpy(e.data, data, length);
	fWrite.store(w + 1, std::memory_order_release);
	fReceived++;
}


bool
GxHaikuMidi::Pop(GxMidiEvent* event)
{
	uint32_t r = fRead.load(std::memory_order_relaxed);
	if (r == fWrite.load(std::memory_order_acquire))
		return false;
	*event = fQueue[r & (kSize - 1)];
	fRead.store(r + 1, std::memory_order_release);
	return true;
}
