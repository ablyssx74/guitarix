/*
 * V\OS audio backend for Guitarix (included by gx_haiku_audio.h): the same GxHaikuAudio interface, on the media2 kit.
 *
 * One filter node in PipeWire's graph (guitar in -> stereo out), linked to the default audio input and output. The DSP runs
 * in the node's cycle, on PipeWire's real-time thread. The engine is built for one block size; a cycle of a whole number of
 * blocks is processed in place, any other size goes through two small queues (one block of extra delay).
 */
#ifndef GX_VOS_AUDIO_H
#define GX_VOS_AUDIO_H


class GxVosUnit;

class GxHaikuAudio {
public:
							GxHaikuAudio();
							~GxHaikuAudio();

	// The graph's sample rate and the block size (GUITARIX_FRAMES, else 256). Always true: nothing to set up on V\OS.
	static	bool			DetectSettings(uint32* rate, int32* frames);

			status_t		Start(GxHaikuProcessFn fn, void* arg, uint32 rate = 0, int32 frames = 0,
								int32 inputChannel = 0);
			void			Stop();
			bool			IsRunning() const { return fUnit != NULL; }

			void			GetStats(GxHaikuAudioStats* stats) const;
			void			ResetStats();
			const std::string&	Error() const { return fError; }

private:
			GxVosUnit*		fUnit;
			std::string		fError;
};


#endif	// GX_VOS_AUDIO_H
