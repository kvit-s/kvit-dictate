# Webcam recordings for whispered and silent dictation

Kvit Dictate can save webcam video alongside each audio recording. Transcription
still uses the microphone alone. The experiments below propose ways to measure
whether video can help someone dictate English notes quietly in a noisy room or
by mouthing words silently. The published accuracy figures come from other
projects, reviewed on 26 December 2026.

To dictate by lip reading instead of the microphone, see
[Dictating by lip reading](lip-reading.md). That is a separate input with
[recordings of its own](lip-reading.md#saving-dictations), and the ones described
here are made only when you dictate by voice. The app doesn't combine sound and picture. This page is about data for
trying that.

## Recording files

Select a webcam under **Settings → Lip reading**. Under **Advanced settings → Voice recordings**,
select **Save audio and text** and **Also save video from the lip reading camera**.
Video is off by default. If you previously chose a different camera for voice recordings,
video stays off until you select it again. If the camera is unavailable, dictation continues with audio.
The tray shows recording status. Choose **Open the recordings folder** from the
tray menu to find the session folders.

| File | Contents |
|---|---|
| `audio.wav` | Mono audio at 16,000 samples per second, including quiet passages before speech detection. |
| `events.jsonl` | The session settings, whether video was requested, and the transcript as the recognizer updated it. |
| `video.mp4` | The full camera view in H.264, without sound. The recorder prefers 1280 × 720 at 30 frames per second by default. |
| `video.csv` | One row per camera image linking video time to the corresponding position in the WAV file. |

Voice video and lip reading use the same camera settings. Both prefer 1280 × 720 at
30 frames per second and choose a supported mode if that one is unavailable.

If the camera uses automatic exposure and allows a lower frame rate in dim
light, Kvit asks it to keep a constant frame rate for the recording. This can
make the picture darker. Kvit restores the previous low-light compensation
setting when each part ends and leaves manual exposure alone. See Microsoft's
[camera control reference](https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/ksproperty-cameracontrol-auto-exposure-priority).
Drivers may reject the request. If the app is forcibly terminated or the
camera is unplugged, Kvit may be unable to restore the setting.

The camera starts when the dictation recording starts. It can take time to
deliver the first frame, so a very short session may have only audio. Editing
pauses both devices. Resuming continues the WAV file and starts a new video
part, such as `video-2.mp4` and `video-2.csv`. Esc deletes the session's video
and timing files while retaining the usual audio history. **Do not record this
session** in the tray menu deletes the current audio, transcript and video and
skips text recovery for that session.

For alignment, `frame` counts camera images from zero in each part. Encoders
can repeat pictures to fill the requested frame rate. Match MP4 presentation
times to the nearest CSV timestamps instead of joining on frame numbers.
The `video_100ns` column measures
time from that part's first frame in units of 100 nanoseconds. Divide
`audio_sample` by 16,000 to get seconds from the start of the WAV. For example,
if the first row has `audio_sample` equal to 3,200, the picture starts 0.2
seconds into the sound. Ignore negative positions. The [recorder](../src/webcam.cpp)
marks the clock as `device` when it can use the camera timestamp, or `estimated`
when it relies on frame intervals and arrival time. Verify alignment on visible
lip closures before training, especially for estimated times.

Allow about 1.35 GB per hour at 720p or 2.7 GB per hour at 1080p for video
and 115 MB per hour for audio. Actual video size varies. The existing
[history limits](../src/corpus.cpp) apply to the whole session. Under **Advanced settings → Recording limit**,
choose how much space voice and lip reading recordings share. At the default
8 GiB limit, roughly six hours at 720p or three at 1080p can fill the store. When a
new recording starts, Kvit can delete older sessions, including audio and text,
to meet the limits. A zero byte or age limit disables that limit. Keep the
recordings, labels and any personal model files out of source control.

## Recording summary and labels

Choose **Recording summary** from the tray menu. The window lists recordings
newest first, including sessions where the recognizer produced no text. Use
**Refresh** after a recording finishes. **Open folder** opens the selected
session. The summary reads file sizes and timestamps without playing the
audio or decoding video.

- **Recordings** counts session folders with a nonempty WAV recording and an
  event log. Audio duration comes from the number of samples. Disk use includes
  files in the session folders, including video, labels and event logs.
- **Audio and video** counts each session once, including sessions with several
  video parts. Paired time estimates the overlap by adding the intervals between
  consecutive frames in each part with a nonempty MP4 and timing file. Both
  positions must fall inside the WAV. Gaps longer than a quarter of a second
  are excluded. These numbers do not establish whether a face was visible or
  the sound was clear.
- **Camera fps** shows the average number of frames delivered per second before
  encoding. Kvit divides the number of intervals between images by their total
  duration across all parts. Editing pauses are excluded. The rate can be lower
  than the MP4 playback rate.
- **Start delay** shows the time from the start of the WAV to the first image
  of the first video part. A dash means the timing information is missing.
- **Voice and background** counts manual labels across all listed recordings.
  The whispered and noisy counts both include whispers in noise. An unlabelled
  field leaves the condition unknown.

Select a recording or use Ctrl or Shift to select several. Choose **Voice**
and **Background**, then **Apply to selection**. **Leave unchanged** keeps
each recording's current value for that field. **Unlabelled** clears it.
For a softly voiced sentence, use **Soft voice**. For an unvoiced whisper,
use **Whispered**. Use **Silent** for mouthing words without sound.

Kvit stores the two fields in `labels.json` next to the WAV. The `voice` value
is `spoken`, `soft`, `whispered` or `silent`. The `background` value is `quiet`
or `noisy`. Missing files and empty values indicate unlabelled recordings.
Labels apply to a whole session and do not change future recordings, recognition
settings or the original transcript.

## Quiet speech in noise

Start with the existing microphone and camera. In [Whisper-Flamingo, table 2](https://arxiv.org/html/2406.10082v1),
researchers mixed background voices into English speech at equal power.
Word error fell from 12.6% for the tuned audio model to 7.0% with video.
The speakers talked aloud. In [AISHELL6-Whisper, table 3](https://arxiv.org/html/2509.23833v1),
the speakers whispered Mandarin in a quiet room. Adapting the audio model
reduced character error from 18.93% to 4.34%. Adding video reduced it to
4.13%. Neither experiment measures faint English whispers in a noisy room.

Record ordinary speech, quiet voiced speech and actual whispers in both quiet
and noisy conditions. Include a steady fan and competing speech as separate
cases. For each take, write down the intended words before viewing results.
Check whether the microphone recorded the whisper at all. Use the same clips
for each comparison.

1. Compare the current transcript against the whole WAV decoded without the speech detector.
   This reveals words lost at the point where the software decides speech began.
2. Compare an audio model adapted to whispers, video alone, and audio plus video using
   [Whisper-Flamingo](https://github.com/roudimit/whisper-flamingo) or
   [Auto-AVSR](https://github.com/mpc001/auto_avsr). Use identical time spans.
3. Repeat the tests on a later day with new notes. Count missing utterances,
   words taken from background speech and time spent correcting each note.

If the signal is faint, try reducing the distance to the microphone first.
Check whether device noise suppression removes soft speech. Increasing gain
also amplifies background sound and cannot restore missing words. The saved
mono WAV cannot separate microphone channels for directional processing.
If the voice is repeatedly masked, compare a close microphone or a directional
microphone aimed at the speaker, with the noise source off to the side.

## Existing projects

| Project | Useful implementation | Limit of the evidence |
|---|---|---|
| [Hush](https://github.com/sam-siavoshian/hush) | In a [separate training mode](https://github.com/sam-siavoshian/hush/blob/main/hush/voice.py), a local copy of Whisper transcribes free speech. Hush saves small images of the mouth with the words and discards the sound. Its [training code](https://github.com/sam-siavoshian/hush/blob/main/hush/adapt.py) can use these examples before the silent ones. | The authors [tested the added speech data](https://github.com/sam-siavoshian/hush/blob/main/docs/research/voice_labels.md) on people speaking aloud. They also say they did not try the live microphone path on hardware. |
| [Silentflow](https://github.com/e-yc/silentflow) | A browser records free speech or prompted sentences. The [server](https://github.com/e-yc/silentflow/blob/main/silentflow/pipeline.py) uses the audio to label spoken clips and evaluates the lip reader separately. | Personal training is on its task list. Video goes to the configured server. |
| [Fonitik](https://github.com/thedhruvhegde/fonitik) | During setup on Mac, speech recognition checks read-aloud prompts. Its [training script](https://github.com/thedhruvhegde/fonitik/blob/main/lipread/finetune.py) can combine spoken and silent clips and exclude every take of a test sentence. | Scripted practice. It uses the evaluation clips to choose a model, so an independent test is still needed. |
| [Lipflow](https://github.com/amywork777/lipflow) and [Silent Dictation for Windows](https://github.com/josh-botha-p2100/silent-dictation) | Lipflow has a Windows client and [personal training](https://github.com/amywork777/lipflow/blob/main/lipflow/dictation.py). The Windows Silent Dictation app [saves corrections](https://github.com/josh-botha-p2100/silent-dictation/blob/main/sd/fixlast.py) with the mouth images for later training. | Correcting a lip reading supplies an example. A voice-only take in the latter app has no mouth images to correct. |
| [Mindreader](https://github.com/cambaughn/mindreader) and [Ke Wang’s Silent Dictation](https://github.com/KeWang0622/silent-dictation) | Mac experiments with a [PyTorch implementation of FLARE](https://github.com/KeWang0622/silent-dictation/blob/main/silentdict/train.py), including a choice of which layers to train. [Speechless](https://github.com/railty/lips) documents a Windows implementation using an NVIDIA GPU. | Mindreader reports one person’s results. Speechless demonstrates a Windows design but does not establish accuracy for a particular webcam. |

Hush comes closest to learning from ordinary speech. I did not find a project
that demonstrated how much automatically collecting everyday spoken dictation
improves later, spontaneous silent notes on a different day.

## Evidence for accuracy

**Astra videos.** [OpenAI describes motion and sound analysis](https://openai.com/index/introducing-gpt-6-3-astra/).
That capability alone does not establish the accuracy of captions on silent
footage. In a [review of nine public demonstrations, §5.4](https://arxiv.org/pdf/2612.29847#page=16),
only three compared the proposed transcript with known words. One claim of
perfect accuracy was withdrawn, and the topic of a viral courtside conversation
was already public. The review summarizes other people’s tests.

On one 52-second podcast clip with the audio removed, Alex Volkov reported that
Astra alone matched 15 of 184 words. After running four specialist lip readers
and combining their outputs, the system reportedly reached 71.7% word accuracy.
[Mike Russell’s separate demonstration](https://creatormagic.ai/blog/gpt-6-3-astra-video-audio-tests/)
reported 88 of 102 words correct, also using a specialist model. Neither clip
tests someone composing a note without making a sound.

**Speaking aloud and mouthing.** A camera cannot reliably distinguish sounds
such as *p*, *b* and *m* from the lip closure alone. Context helps, but a plausible
substitution can change a name or number. Mouth movements also change when
people stop voicing words. [Petridis and colleagues](https://arxiv.org/abs/1802.06399)
measured this effect on digits and short phrases. For a larger paired comparison,
[Hush reports](https://github.com/sam-siavoshian/hush/blob/main/docs/research/r6_silent.md)
35.4% word error on spoken video and 70.4% on silent video of one person saying
the same sentences. Word error rate counts substitutions, missing words and
extra words per 100 reference words. Lower is better.

**Training on ordinary speech.** In a [20-speaker study, table 4](https://arxiv.org/html/2409.00986v1),
adapting a lip reader to each speaker’s appearance and language reduced average
word error from 47.3% to 43.4% with five minutes of video and to 40.9% with
45 minutes. The speakers were talking aloud. In Hush’s smaller experiment,
adding 150 automatically transcribed examples before 20 examples with known
text reduced word error from 43.9% to 39.3% across three test speakers. Again,
the speakers talked aloud during the test.

**Training on silent speech.** [Mindreader’s author](https://github.com/cambaughn/mindreader/blob/main/docs/report.md)
trained FLARE on 113 silently mouthed examples, about seven minutes of video.
These results compare the same 28 additional sentences before and after training.

| Silent sentences | Original word error rate | After training | Exact sentences after training |
|---|---:|---:|---:|
| Everyday phrases | 49.3% | 13.3% | 5 of 10 |
| Phonetically varied sentences with less predictable words | 72.9% | 48.6% | 1 of 18 |
| All sentences | 64.7% | 36.3% | 6 of 28 |

The author found casual mouthing less reliable than reading prompts. The
[experiment log](https://github.com/cambaughn/mindreader/blob/main/docs/learnings.md)
also describes selecting training settings using evaluation results. Treat this
as an example of what can improve, with considerable uncertainty about new notes.
In a separate [Windows project’s development tests](https://huggingface.co/alisharjeell/SilentWhisper3.5),
Kespora reports 58.25% and 40.00% word error on two silent sets. Its 3.80%
result used a microphone for short whispers on a different set.

## Silent dictation experiment

1. **Public recordings.** Start with a subset of [Cornell’s SoniSpeech](https://ecommons.cornell.edu/entities/publication/6328648d-caa4-4314-9655-449c59e47918).
   One speaker recorded the same English sentences aloud and silently in front
   of a laptop. Use only the video for recognition. The [paper’s 26.3% error rate](https://arxiv.org/html/2608.00803v1)
   was measured with ultrasonic sensing glasses. [Hush’s comparison script](https://github.com/sam-siavoshian/hush/blob/main/eval/sonispeech_train.py)
   provides a starting point for separating sessions and removing repeated texts.
2. **Model selection.** Compare [Auto-AVSR](https://github.com/mpc001/auto_avsr)
   on mouth images with [FLARE](https://arxiv.org/html/2610.19559v1) on the same
   images, then try adding the face in the public data. Choose on development
   clips. Start personal training with only the visual input layers adjustable.
   Keep the language model, vocabulary and decoding settings fixed so that
   changes in wording preferences cannot explain a visual improvement.
3. **Personal pilot.** Across several sittings, collect about 150 usable spoken
   phrases during normal work and 60 separate silent practice phrases. Reserve
   another 20 silent phrases for choosing settings. On a later day, record 40 new
   short notes both silently and aloud, alternating which comes first. Include
   names, numbers, negations and technical terms. For ten more spontaneous silent
   notes, write down the intended words immediately, before seeing any prediction.
   Keep these results separate from read prompts. These counts are starting
   estimates for a pilot.
4. **Comparison.** Start from the same original model for every row. Keep all
   versions of each sentence in the same group, including spoken duplicates,
   retries and corrections. Exclude test text from training, vocabulary hints and
   prompt selection. Reserve the last day until every setting is fixed.

| Training examples | Question answered by the silent test |
|---|---|
| None | How well does the original model work? |
| 150 spoken | Does routine dictation alone help? |
| 60 silent | How much does deliberate practice help? |
| 150 spoken, then the same 60 silent | Does the extra video improve on silent practice alone? |

For the spoken control, remove the audio track entirely before lip reading.
Keep scripts and reference text outside model input. Count failed recordings
and empty guesses. Include clips of resting, smiling and looking away to measure invented
text. Report raw and normalized word errors using [the existing metrics](../bench/metrics.py),
exact notes, mistakes in critical words, and elapsed time through the last
correction. Compare with typing similar notes, rotating the assignment of notes
to methods to avoid a rehearsal advantage. If quiet speech is acceptable, measure
whispered audio alone and with the camera on the same whispered takes.

Keep collecting spoken video only if it improves silent notes over silent practice
alone on fresh sessions. If the result is close, repeat on another day. Before
adding live display, require a repeatable time saving over typing after corrections,
and report any uncorrected changes in meaning separately.

## Preparation and live dictation

- **Timing.** Locate phrases in the recorded sound and match them to video
  frames using the CSV. Transcript arrival time can be misleading.
  The [audio replay tool](../bench/ab_service.py) documents a case where the next
  phrase had already begun 4.5 seconds before the first transcript arrived.
- **Training text.** [The app](../src/main.cpp) distinguishes recognizer output,
  rewrites and the final edit buffer. Start with the words heard in the audio.
  Reject uncertain alignments and check a sample against the recording. If
  someone says “Monday, sorry, Tuesday” and submits “Tuesday”, the video still
  includes all three words. Use corrections only when they match the take.
- **Display.** [Lip reading](lip-reading.md) shows a sentence once the lips have
  rested, with the usual correction window. To show words earlier, compute
  visual features during capture, as [Hush does](https://github.com/sam-siavoshian/hush/blob/main/hush/stream.py).
  Time the first useful preview and the final draft after stopping, reporting
  median and 95th percentile delays. Count revisions and check for accumulating
  delay on longer notes. Processing a complete clip quickly does not establish
  that live words will stay stable.

## Model distribution

Record the exact model revision and its terms before distributing any weights.
[Auto-AVSR distinguishes its code licence from model terms](https://github.com/mpc001/auto_avsr#license).
[Ke Wang’s installer](https://github.com/KeWang0622/silent-dictation/blob/main/setup.sh)
pins an [older FLARE release](https://huggingface.co/Anony94/FLARE-checkpoints/blob/6187ad650dc1786a8efc8b6bfbee37bbf62c4b2e/README.md)
marked CC BY-NC 4.0. The [December 22 release](https://huggingface.co/Anony94/FLARE-checkpoints/blob/4274a85d71186eda7ac425e13e0de27596b3265a/README.md)
lists MIT. The model host reports the same SHA-256 for the large fine-tuned
model in both revisions. Keep any training on the noncommercial SoniSpeech data
separate from models intended for distribution.
