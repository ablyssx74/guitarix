// V\OS audio backend: see gx_vos_audio.h.
#include "gx_haiku_audio.h"

#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#if defined(__SSE__)
#	include <xmmintrin.h>
#endif

#include <media2/MediaConnection.h>
#include <media2/MediaGraph.h>
#include <media2/MediaUnit.h>
#include <ObjectList.h>
#include <OS.h>


static const uint32 kMaxCycle = 8192;
static const int32 kDefaultFrames = 256;


class GxVosUnit : public BMediaUnit {
public:
	GxVosUnit(int32 block, int32 inputChannel)
		:
		BMediaUnit("Guitarix", B_MEDIA_FILTER),
		fProcess(NULL),
		fArg(NULL),
		fBlock(block),
		fInputChannel(inputChannel),
		fRate(0),
		fLinked(false),
		fInFill(0),
		fOutFill(0),
		fFtz(false)
	{
		fIn = new BMediaInput("in");
		fIn->SetAcceptedTypes(B_MEDIA_TYPE_BIT(B_MEDIA_RAW_AUDIO));
		RegisterInput(fIn);
		static const char* const kNames[2] = { "out_L", "out_R" };
		for (int i = 0; i < 2; i++) {
			fOut[i] = new BMediaOutput(kNames[i]);
			fOut[i]->SetAcceptedTypes(B_MEDIA_TYPE_BIT(B_MEDIA_RAW_AUDIO));
			RegisterOutput(fOut[i]);
		}
		ResetStats();
	}

	virtual ~GxVosUnit()
	{
		Unlink();
		Stop();
		UnregisterInput(fIn);
		delete fIn;
		for (int i = 0; i < 2; i++) {
			UnregisterOutput(fOut[i]);
			delete fOut[i];
		}
	}

	// NULL: the node stays silent. Set while the graph runs, so the function pointer is the last thing written.
	void SetProcess(GxHaikuProcessFn fn, void* arg)
	{
		fArg = arg;
		fProcess.store(fn);
	}

	uint32 Rate() const { return fRate.load(); }
	int32 Block() const { return fBlock; }
	bool InputLinked() const
	{
		for (size_t i = 0; i < fLinks.size(); i++) {
			if (fLinks[i].side == 0)
				return true;
		}
		return false;
	}

	// The links to the default devices. PipeWire registers the node's ports a moment after Start(): wait for them.
	void Link()
	{
		BMediaGraph* graph = BMediaGraph::Instance();
		if (graph == NULL || fLinked)
			return;
		fLinked = true;

		for (int tries = 0; tries < 200; tries++) {
			uint32 port;
			int ready = graph->GetConnectionPortIds(fIn, &port, 1) > 0 && port != 0;
			for (int i = 0; i < 2; i++)
				ready += graph->GetConnectionPortIds(fOut[i], &port, 1) > 0 && port != 0;
			if (ready == 3)
				break;
			snooze(10000);
		}

		for (int side = 0; side < 2; side++) {	// 0: capture, 1: playback
			media_client_id device = 0;
			status_t status = side == 0 ? graph->GetDefaultAudioInput(&device) : graph->GetDefaultAudioOutput(&device);
			if (status != B_OK) {
				fprintf(stderr, "[Guitarix] no default audio %s\n", side == 0 ? "input" : "output");
				continue;
			}
			BObjectList<BMediaGraph::ForeignPort, true> all(8);
			graph->GetForeignPorts((uint32)device, &all);
			const char* wanted = side == 0 ? "out" : "in";
			BMediaGraph::ForeignPort* ports[2] = { NULL, NULL };
			for (int32 i = 0; i < all.CountItems(); i++) {
				BMediaGraph::ForeignPort* port = all.ItemAt(i);
				// a playback device's monitor ports are "out" ports, so they are not picked for playback
				if (port->direction != wanted)
					continue;
				if (port->channel == "FR" || (ports[0] != NULL && ports[1] == NULL))
					ports[1] = port;
				else if (ports[0] == NULL)
					ports[0] = port;
			}
			if (ports[0] == NULL)
				ports[0] = ports[1];
			if (ports[1] == NULL)
				ports[1] = ports[0];
			if (ports[0] == NULL)
				continue;

			// one guitar on one input channel; both outputs on the speakers
			const int count = side == 0 ? 1 : 2;
			for (int i = 0; i < count; i++) {
				const int channel = side == 0 ? (fInputChannel == 1 ? 1 : 0) : i;
				status = side == 0 ? graph->Connect(ports[channel], fIn) : graph->Connect(fOut[i], ports[channel]);
				if (status == B_OK)
					fLinks.push_back(Foreign{ *ports[channel], side, i });
				else
					fprintf(stderr, "[Guitarix] cannot connect to %s: %s\n", ports[channel]->name.String(), strerror(status));
			}
		}
	}

	// V's media kit crashes (in PipeWireBackend::_ForeignLinkRemoved) if a node goes while links of it remain
	void Unlink()
	{
		BMediaGraph* graph = BMediaGraph::Instance();
		if (graph != NULL) {
			for (size_t i = 0; i < fLinks.size(); i++) {
				if (fLinks[i].side == 0)
					graph->Disconnect(&fLinks[i].port, fIn);
				else
					graph->Disconnect(fOut[fLinks[i].channel], &fLinks[i].port);
			}
		}
		fLinks.clear();
		fLinked = false;
	}

	void ResetStats()
	{
		fCallbacks = fUnderruns = 0;
		fLastUs = 0;
		fPeriodSum = fPeriodMax = fLoad = 0;
		fPeak = 0;
		fCycle = 0;
	}

	void GetStats(GxHaikuAudioStats* s)
	{
		memset(s, 0, sizeof(*s));
		s->sampleRate = fRate.load();
		s->bufferFrames = fBlock;
		s->realtimeConfigured = true;
		s->inputConnected = InputLinked();
		s->callbacks = fCallbacks;
		s->underruns = fUnderruns;
		s->periodAvgUs = fCallbacks > 1 ? fPeriodSum / (double)(fCallbacks - 1) : 0;
		s->periodMaxUs = fPeriodMax;
		s->loadPercent = fLoad;
		s->inputPeak[0] = fPeak;
		fPeak = 0;
		s->estimatedLatencyMs = s->sampleRate ? fCycle * 1000.0 / s->sampleRate : 0;	// one graph cycle
	}

protected:
	// PipeWire's real-time thread
	virtual void ProcessCycle(uint32 frames) override
	{
		size_t size;
		const float* in = (const float*)BufferFor(fIn, &size);
		float* out[2];
		for (int i = 0; i < 2; i++)
			out[i] = (float*)BufferFor(fOut[i], &size);
		for (int i = 0; i < 2; i++) {
			if (out[i] == NULL)
				out[i] = fScratch[i];
		}
		fRate.store(SampleRate());
		fCycle = frames;

		GxHaikuProcessFn process = fProcess.load();
		if (process == NULL || frames > kMaxCycle) {
			for (int i = 0; i < 2; i++)
				memset(out[i], 0, frames * sizeof(float));
			return;
		}
#if defined(__SSE__)
		if (!fFtz) {
			_mm_setcsr(_mm_getcsr() | 0x8040);		// flush denormals to zero
			fFtz = true;
		}
#endif
		static const float kSilence[kMaxCycle] = {};
		if (in == NULL)
			in = kSilence;

		const bigtime_t start = system_time();
		if (fLastUs != 0) {
			const double period = (double)(start - fLastUs);
			fPeriodSum += period;
			if (period > fPeriodMax)
				fPeriodMax = period;
		}
		fLastUs = start;
		for (uint32 i = 0; i < frames; i++) {
			const float v = fabsf(in[i]);
			if (v > fPeak)
				fPeak = v;
		}

		if (fInFill == 0 && fOutFill == 0 && frames % fBlock == 0) {
			for (uint32 done = 0; done < frames; done += fBlock)
				_Run(process, in + done, out[0] + done, out[1] + done);
		} else {
			memcpy(fInQueue + fInFill, in, frames * sizeof(float));
			fInFill += frames;
			uint32 used = 0;
			while (fInFill - used >= (uint32)fBlock && fOutFill + fBlock <= 2 * kMaxCycle) {
				_Run(process, fInQueue + used, fOutQueue[0] + fOutFill, fOutQueue[1] + fOutFill);
				used += fBlock;
				fOutFill += fBlock;
			}
			fInFill -= used;
			memmove(fInQueue, fInQueue + used, fInFill * sizeof(float));
			if (fOutFill >= frames) {
				fOutFill -= frames;
				for (int i = 0; i < 2; i++) {
					memcpy(out[i], fOutQueue[i], frames * sizeof(float));
					memmove(fOutQueue[i], fOutQueue[i] + frames, fOutFill * sizeof(float));
				}
			} else {
				// short only while the first block fills up
				for (int i = 0; i < 2; i++)
					memset(out[i], 0, frames * sizeof(float));
				fUnderruns++;
			}
		}

		fCallbacks++;
		const double budget = frames * 1000000.0 / (double)fRate.load();
		fLoad = fLoad * 0.9 + ((double)(system_time() - start) / budget * 100.0) * 0.1;
	}

private:
	void _Run(GxHaikuProcessFn process, const float* in, float* left, float* right)
	{
		float clean[kMaxCycle];
		for (int32 i = 0; i < fBlock; i++)
			clean[i] = in[i] == in[i] ? in[i] : 0.0f;		// NaN guard
		process((uint32)fBlock, clean, left, right, fArg);
	}

	struct Foreign {
		BMediaGraph::ForeignPort port;
		int side, channel;
	};

	std::atomic<GxHaikuProcessFn>	fProcess;
	void*			fArg;
	int32			fBlock;
	int32			fInputChannel;
	std::atomic<uint32>	fRate;
	BMediaInput*	fIn;
	BMediaOutput*	fOut[2];
	std::vector<Foreign>	fLinks;
	bool			fLinked;
	float			fInQueue[2 * kMaxCycle];
	float			fOutQueue[2][2 * kMaxCycle];
	float			fScratch[2][kMaxCycle];
	uint32			fInFill, fOutFill;
	bool			fFtz;
	// statistics (written by the audio thread)
	uint64			fCallbacks, fUnderruns;
	bigtime_t		fLastUs;
	double			fPeriodSum, fPeriodMax, fLoad;
	float			fPeak;
	uint32			fCycle;		// frames per cycle, as PipeWire chose it
};


// The engine needs the sample rate before it can be started, and only a linked node is told it: the node is made (silent)
// by the first DetectSettings() and taken over by Start().
static GxVosUnit* sSpare = NULL;


static int32
WantedFrames()
{
	const char* wanted = getenv("GUITARIX_FRAMES");
	const int frames = wanted != NULL ? atoi(wanted) : 0;
	// a power of two, which the convolver needs
	if (frames >= 64 && frames <= 4096 && (frames & (frames - 1)) == 0)
		return frames;
	return kDefaultFrames;
}


static GxVosUnit*
MakeUnit(int32 frames, int32 inputChannel, std::string* error)
{
	char latency[32];
	snprintf(latency, sizeof(latency), "%d/48000", (int)frames);
	setenv("PIPEWIRE_LATENCY", latency, 0);
	// Held at the engine's block size while Guitarix runs, as a JACK program would: the convolver's worker threads need one
	// block per cycle. With several blocks in a row (PipeWire's own choice can be 1024) it overloads and Guitarix bypasses.
	setenv("PIPEWIRE_QUANTUM", latency, 0);

	GxVosUnit* unit = new GxVosUnit(frames, inputChannel);
	const status_t status = unit->Start();
	if (status != B_OK) {
		fprintf(stderr, "[Guitarix] no audio: %s (is PipeWire running?)\n", strerror(status));
		if (error != NULL)
			*error = std::string("cannot start the audio node: ") + strerror(status);
		delete unit;
		return NULL;
	}
	unit->Link();
	for (int i = 0; i < 100 && unit->Rate() == 0; i++)
		snooze(10000);
	return unit;
}


static int32
InputChannel()
{
	const char* wanted = getenv("GUITARIX_INPUT_CHANNEL");
	return wanted != NULL && atoi(wanted) == 2 ? 1 : 0;
}


GxHaikuAudio::GxHaikuAudio()
	:
	fUnit(NULL)
{
}


GxHaikuAudio::~GxHaikuAudio()
{
	Stop();
}


bool
GxHaikuAudio::DetectSettings(uint32* rate, int32* frames)
{
	*frames = WantedFrames();
	if (sSpare == NULL)
		sSpare = MakeUnit(*frames, InputChannel(), NULL);
	*rate = sSpare != NULL && sSpare->Rate() != 0 ? sSpare->Rate() : 48000;
	return true;
}


status_t
GxHaikuAudio::Start(GxHaikuProcessFn fn, void* arg, uint32, int32 frames, int32 inputChannel)
{
	if (fUnit != NULL)
		return B_BUSY;
	fError.clear();
	const int32 block = frames > 0 && frames <= (int32)kMaxCycle ? frames : WantedFrames();
	if (sSpare != NULL && sSpare->Block() == block) {
		fUnit = sSpare;
		sSpare = NULL;
	} else
		fUnit = MakeUnit(block, inputChannel != 0 ? inputChannel : InputChannel(), &fError);
	if (fUnit == NULL)
		return B_ERROR;
	fUnit->SetProcess(fn, arg);
	return B_OK;
}


void
GxHaikuAudio::Stop()
{
	if (fUnit == NULL)
		return;
	fUnit->SetProcess(NULL, NULL);
	delete fUnit;
	fUnit = NULL;
}


void
GxHaikuAudio::GetStats(GxHaikuAudioStats* stats) const
{
	if (fUnit != NULL)
		fUnit->GetStats(stats);
	else
		memset(stats, 0, sizeof(*stats));
}


void
GxHaikuAudio::ResetStats()
{
	if (fUnit != NULL)
		fUnit->ResetStats();
}
