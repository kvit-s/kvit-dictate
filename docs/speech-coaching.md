# Using dictation to improve how you speak

Written 2026-12-13. Status: research, two scripts under `bench/`, an experiment (section 6), and
the speech habits page of section 4.1, which is built (tray menu **Speech habits…**,
`src/speech_habits.{h,cpp}`) but not yet in a released version.

kvit-dictate records, when the corpus is switched on (`src/corpus.h`), every dictation session as
audio plus the text the speech model heard. Someone who dictates for an hour a day therefore has
a large, private record of their own everyday speech. This document asks whether that record can
help the speaker reduce filler words ("um", "uh"), repeated words ("what what what"), sentences
abandoned halfway, and possibly work on pronunciation and accent. It covers what the research
says works (section 1), which tools already exist (section 2), what kvit-dictate can measure today
(section 3), and what could be built into it (section 4). Section 5 is the recommendation, and
section 6 an experiment in which three audio-capable language models were asked to judge two
dictation recordings rather than transcribe them.

The short answer is that the habits of fluent speech (fillers, repeats, broken sentences) suit a
dictation app well, because the best-supported method is to make the speaker aware of their own
habits in recordings of their own speech, and the app already holds those recordings. Accent and
pronunciation fit less well: they need controlled drills and sound-by-sound scoring, and the
app's speech model hides mispronunciations by guessing the intended word.

## 1. What the research says works

### 1.1 Filler words and repeats

The behavioural method with the most direct evidence is **awareness training**, the first part
of a technique called habit reversal. The speaker learns to describe their own fillers, then
practises spotting them in recordings of their own speech, and is told each time one occurs.
Some versions add a **competing response**: a short silent pause in place of the filler.

| Study | People | What was done | Result |
|---|---|---|---|
| Mancuso & Miltenberger 2016 | 6 students, 5-minute speeches | Awareness training plus a competing response | Fillers fell immediately for all six |
| Spieler & Miltenberger 2017 | 4 | Awareness training alone | Reductions, but everyone needed booster sessions |
| Montes et al. 2019 | 4 | Awareness training alone | Reductions without boosters |
| Pawlik & Perrin 2020 | 4 | Awareness training plus a trained pause | All reduced fillers; only one used the pause much |
| Göhring & Bördlein 2025 | replication | Awareness training | 0.4–0.6 fillers per minute after training, held at follow-up |

These are small single-case studies of students giving short speeches, about 30 people in
total, and none reports a standardised effect size. They agree with each other, though, and a
2022 review (Luiselli) found the same pattern across seven studies.

**Real-time cues or review afterwards.** One study compared the two directly (WSCoach, arXiv
2025, not peer-reviewed): 24 students held 25-minute conversations on six days. One group heard
a short cue about one second after each unwanted word; the other reviewed each conversation in an
app afterwards. Both groups cut their unwanted words at the same rate during training. Eight
days after the tool was taken away, the real-time group was at 0.60 of its starting rate and the
review group at 0.86 (p = .04), and in both groups the gains were fading. Real-time cues were
rated much more distracting (4.1 against 1.8 on their scale); most people got used to them in
two or three days, but one participant got worse. An older study of speakers who received a cue
every 20 seconds (Rhema, 2015) found them more satisfied with that than with continuous feedback.
There is also a known cost to dividing attention: speakers doing a second task produce more
filled pauses and repetitions, so an alert that demands attention can add the disfluency it is
meant to remove.

**How much is normal.** Ordinary conversation has about 2 to 6 disfluencies per 100 words, all
kinds together (Bortfeld et al. 2001); one later paper puts it near 8 % of words. Rates go up
when people explain abstract things or direct someone through a task, which describes much of
what people dictate. "Uh" and "um" are words that signal a coming short or long delay (Clark &
Fox Tree 2002), and listeners use them: the word after "uh" is recognised faster. They still
have a social cost: in listener studies, filled pauses lowered how ready and certain a speaker
seemed, and repetitions lowered perceived competence.

**The "replace it with a pause" advice** is only partly supported. In the Pawlik & Perrin study
fillers fell although the trained pause was rarely used, and one listener study rated silent
pauses worse than "um". A meta-analysis of second-language fluency found that what listeners
notice most is a pause **inside** a clause (correlation with fluency ratings r = −0.72), much
more than a pause between clauses (r = −0.48); speech rate was the strongest single predictor
(r = 0.76) and the count of self-corrections mattered little (r = −0.20). The useful version of
the advice is therefore to pause at the end of a phrase rather than in the middle of one.

**Repeating the same content.** Saying the same short talk three times in less time each round
(the "4/3/2" task) raises speech rate and cuts hesitations, with some carry-over to new topics
(de Jong & Perfetti 2011).

**Self-judgement is unreliable.** People rate their own speech poorly (r = 0.18 with outside
raters in one study), which is an argument for counting rather than relying on impressions.

### 1.2 Pronunciation and accent

Researchers separate three things (Munro & Derwing): **intelligibility**, whether the listener
gets the words; **comprehensibility**, how much effort that takes; and **accentedness**, how
different the speech sounds from a native speaker's. They are partly independent: speech with a
strong accent can be fully intelligible. The field's consensus is to train for intelligibility
and comprehensibility rather than to remove the accent, and to start with the errors that
confuse many words (consonant contrasts with a high "functional load") and with rhythm, stress
and intonation, which together explained about half of the variance in comprehensibility ratings
in one study.

| Method | What it is | Evidence |
|---|---|---|
| Explicit instruction in general | Teaching sounds and prosody | Meta-analysis of 86 studies, effect size d ≈ 0.80, but clear mainly on controlled tasks; gains in spontaneous speech are uncertain |
| High-variability phonetic training (HVPT) | Listening drills on minimal pairs ("ship"/"sheep") spoken by many voices | Listening gains g = 0.92 (0.71 corrected for publication bias), levelling off after about 400 minutes; transfer to speaking g = 0.49; typical dose 9 sessions of 36 minutes |
| Shadowing | Repeating a recording a fraction of a second behind it | Weaker evidence (one unpublished 44-study review): helps prosody and fluency, unclear for individual sounds |
| Feedback from speech recognition | An app scores or transcribes the learner's speech | Meta-analysis of 15 studies, g = 0.69 overall; g = 0.86 with explicit corrections against g = 0.50 for plain dictation; training of four weeks or less showed almost nothing (g = 0.07), five to eight weeks g = 1.01 |

Automatic scoring has known limits: the scores are hard to interpret, a misrecognised word does
not tell the learner what to change, and some sounds barely improve. For a dictation app there is
a further problem: a modern speech model uses context to guess the intended word, so a
mispronounced word often comes out spelled correctly. A clean transcript is weak evidence of
clean pronunciation.

## 2. Tools that exist (checked 2026-12-13)

Several products in this area have closed recently: **Poised** (real-time filler feedback in
calls, Windows and Mac) shut down on 8 October 2026, **Microsoft Teams Speaker Coach** was
retired in August 2025, and **Google Interview Warmup** has gone. There is now no live Windows
desktop coach that works across applications.

**Delivery coaches** (fillers, pace, repetition):

| Tool | Feedback | Platform | Price | Audio goes to |
|---|---|---|---|---|
| Yoodli | AI role-plays, review of recordings, meeting add-ins | Web, Zoom/Teams/Meet | $8–20 a month | Cloud |
| PowerPoint Speaker Coach | Live and a report, during slide rehearsal only | Office | Free, English | Microsoft |
| Orai | After each take | Phone, web | $50 a year | Cloud |
| Speeko | Live filler alerts and a report | iPhone | $100 a year | Cloud |
| VirtualSpeech | Scored practice sessions, VR | Web, Quest | $399 a year | Cloud |
| UmActually | After each take | iPhone | $0.99 | On the phone |

**Pronunciation and accent apps**: ELSA Speak (sound-by-sound scoring, $100 a year), BoldVoice
(American accent with coach videos, $150 a year), Speak, Praktika and Loora (conversation
practice with pronunciation comments), Microsoft Reading Coach (free, Windows, aimed at children),
Google Translate's Practice (Android). All except Reading Coach are phone apps, and all score
drills or practice conversations rather than the speaker's everyday speech.

**Services a desktop app could call**:

* **Azure Pronunciation Assessment** scores accuracy per sound, syllable and word, fluency from
  pauses, and (US English) prosody: stress, intonation, rhythm, monotone. It works on unscripted
  speech; Microsoft's recommended pattern is to transcribe first and then assess against that
  transcript. It is billed as speech-to-text, about $1 per audio hour, with 5 free hours a month.
  Audio goes to Microsoft.
* Speechace and SpeechSuper offer similar scoring; SpeechSuper has an offline SDK. Prices on
  request.
* General audio-capable language models (GPT-4o, Gemini) are poor at judging pronunciation:
  a 2025 study found zero-shot scoring "falls well short" of specialised tools, and a 2026
  benchmark found "significant limitations" in catching mispronunciations.

**Voice chat with a language model** (ChatGPT voice, Gemini Live, Claude voice) is useful for
practising conversation and fluency, but none of them is reliable for pronunciation feedback;
in one test ChatGPT's voice mode could not tell a correct "th" from an incorrect one and made up
feedback.

**Open-source parts that run locally**: CrisperWhisper transcribes verbatim, marking "uh" and
"um", false starts and stutters (non-commercial licence); NVIDIA Nemotron 3.5 Transcribe has a
verbatim mode but needs a large GPU; phoneme recognisers such as `wav2vec2-xlsr-53-espeak-cv-ft`
(Apache-2.0) and ZIPA (MIT) output sounds rather than words, which is the input a
goodness-of-pronunciation score needs; OpenPronounce (AGPL) is a self-hosted stand-in for the
Azure service.

## 3. What kvit-dictate can measure today

`bench/speech_habits.py` reads the corpus and prints, per month or week, rates per 100 spoken
words. It prints aggregates only and never writes corpus text to a file.

```
python -I bench/speech_habits.py D:\example\corpus --by week
```

| Measure | How it is found | Works with the current model? |
|---|---|---|
| Filled pauses ("um", "uh") | Counted in the model's text | **No** with Qwen3-ASR, which leaves most of them out; yes with the on-PC Nemotron model, which writes them (`docs/copilot-speech-model.md` §3) |
| Repeated words ("I I", "what what what") | The same word twice in a row, punctuation ignored | Yes: Qwen3-ASR keeps them |
| Repeated phrases ("I don't I don't") | The same two words twice in a row | Yes |
| Broken sentences ("dealing with the. Ooms") | A sentence the model ended on a word that cannot end one, such as "the", "to", "with" | Yes. Qwen3-ASR ends a sentence at a long pause, so this finds pauses in the middle of a phrase and sentences abandoned halfway. In a hand check of 25 matches, 24 were real |
| Discourse fillers and hedges | "kind of", "actually", "I mean", ", like,", "I think", "maybe", "I don't know" | Yes, with the caveat that many uses are not fillers |
| Pace | Words per minute of talking time (silences of 3 s or more removed) | Yes, but dictation is slower than conversation and the number is only useful as a trend |

On the operator's corpus (1,733 sessions, about 105,000 words, September to December 2026) the
whole run takes 16 seconds.

What it cannot see: the true "um" rate under Qwen3-ASR, and anything about pronunciation.

## 4. What could be built

Ordered from cheapest and best supported to most speculative.

### 4.1 A speech habits page

Built 2026-12-13. A page beside the existing dictation history (`src/history.h` writes `history.html` into the
corpus folder and plays each session's recording). It would show the rates from section 3 by
week, the words the speaker repeats most, and a list of recent examples, each with a play button
that starts the recording a few seconds before the moment. This is the awareness training of
section 1.1 built from the speaker's own speech: the speaker hears their own fillers and repeats
in context, regularly, without any change to how dictation works. It is local and private, and
it needs the corpus switched on.

To count "um" and "uh" while dictating with Qwen3-ASR, the page could transcribe the day's audio
a second time with the on-PC Nemotron model, once a day in the background, purely for counting.

### 4.2 Marks in the pill while speaking

The pill already shows the words about a second after they are said, which is the timing the
real-time study used. A repeated word or a filler could be shown dimmed or underlined as it
appears. This is a visual cue rather than a sound, and the speaker is already looking at the pill.
The normaliser, or the speaker's own edit, still removes the filler from what is typed, so the
mark does not cost output quality.

Evidence for: better retention after the tool is removed (0.60 against 0.86 of the starting
rate). Against: rated more distracting, and divided attention can add disfluency. It should be
off by default, follow one chosen habit at a time (the studies trained one or two), and be easy
to switch off for a session.

### 4.3 Say it again

After a session, offer the normaliser's clean version of what was said and let the speaker say
it again from memory, then compare the two counts. This follows the repeated-content evidence
(4/3/2 task) and the "spot it in your own recording" step, but it asks the speaker to stop and
practise, which is a different use from dictating.

### 4.4 Pronunciation from everyday speech

Run Azure Pronunciation Assessment over the dictation audio with the dictated text as the
reference, and keep a running list of the sounds and words most often scored as wrong across
weeks of real speech. No consumer app does this; they all score drills. At the operator's
volume (about 6 hours of audio a month) it would cost about $1 a month after the free hours.
It sends audio to Microsoft, which the app otherwise never does, so it would have to be a
separate, clearly labelled opt-in. A fully local version (phoneme recogniser plus
goodness-of-pronunciation scoring) is possible but research-grade.

The list of problem sounds is then the input for drills, which a dedicated app or a language
model can supply (section 4.5). Section 6 tries a third route: a general audio-capable language
model asked to act as the judge.

### 4.5 What a language model adds

A language model reads text, so it is useful for the text-level habits and for producing
practice material, and not for judging sounds:

* summarising a month of transcripts: how often sentences start with "so", how much hedging there
  is, which sentences were abandoned, with examples;
* showing what was said next to the normaliser's clean version, so the speaker sees which words
  were padding;
* generating drills for the specific problems found: minimal-pair word lists for the sounds
  flagged in section 4.4, or a short paragraph full of the phrases where the speaker tends to
  stall;
* acting as a conversation partner for fluency practice (any of the voice modes in section 2).

## 5. Recommendation

For fillers, repeats and broken sentences, build into kvit-dictate: start with the speech habits
page (4.1), which has the best evidence for its cost and changes nothing about dictation, and add
the pill marks (4.2) as an opt-in once the page shows which habit to target. For accent and
pronunciation, use a dedicated app for drills (BoldVoice or ELSA Speak are the live ones with
sound-level scoring), and treat 4.4 as an experiment to try only if the speaker accepts sending
audio to Microsoft. Whatever is built, the evidence says to expect five to eight weeks of regular
use before a change shows, and to keep measuring after it does, because in every study the gains
faded once the feedback stopped.

## 6. Experiment: audio models as the judge

### 6.1 Method

`bench/speech_judge.py` sends a recording to models that accept audio, with one set of
instructions: act as a speech coach and return a verbatim transcript with every filler; counts of
fillers, repeated words, false starts and pauses in the middle of a phrase; words per minute; up
to ten words whose pronunciation a listener would notice, each with its time and the sound that
differs; a description of the accent; three scores (intelligibility 1–5, comprehensibility 1–9,
fluency 1–9); and three things to practise. It writes each answer to a folder outside the
repository and an `index.html` there with a player and a button per flagged word, so the flags
can be checked by ear.

It was run on 2026-12-13 on two dictations (130 s and 50 s). The longer one was sent twice to see whether
each model agrees with itself. There were two controls, the first sent once to each model and the second
twice. The first is the longer dictation's text read by the Windows synthetic voice "Microsoft David": a US
English voice that says no fillers, so any accent or "um" a model reports in it is invented. The
second is 75 s of a native English speaker reading an audiobook (LibriSpeech speaker 1272, taken
from the public `hf-internal-testing/librispeech_asr_dummy` sample), which tests whether a model
finds foreign-accent errors in any human voice it is asked to criticise.

The models, all reached through OpenRouter with providers that do not keep data: Google's current
Gemini Pro (`~google/gemini-pro-latest`), OpenAI `gpt-audio`, and Qwen `qwen3.8-omni-flash`.
`gpt-audio` answered "please provide the audio" when the instructions came before the recording,
so it gets the recording first. OpenAI's own API could not be used because the account had no
credit.

### 6.2 Results

| | Gemini Pro | OpenAI gpt-audio | Qwen3.8 Omni Flash |
|---|---|---|---|
| "Um"/"uh" in the 130 s clip, two runs | 23, 24 | 2, 2 (mostly left out, as a transcriber does) | 17, 16 |
| Fillers in the same places | 14 of Qwen's 16 positions are also in Gemini's list | — | — |
| Same flagged words on both runs | 5 of 8, with the same diagnosis; the same two sound patterns again in the other recording | 0 of 3, and the flags are not about sounds ("extra word") | 4 of 5, with different diagnoses; its word-stress "errors" describe the standard stress of those words |
| Control 1 (synthetic US voice) | No accent, no fillers; one flag, for a word the voice did say oddly because the text spelled it that way | No accent; one "um" | "Cannot identify an accent" |
| Control 2 (native human reader), two runs | Native North American both times; no fillers; fluency 9 and 9; one or two flags, both naming a variant pronunciation ("says" rhymed with "days") | "Germanic or Scandinavian first language" on one run, "British, first language English" on the other; 5–6 flags, all on proper names | British both times; fluency 9 and 9; on one run 8 flags that describe British pronunciation rather than errors |
| Fluency score /9 for the operator, two runs | 5, 5 | 5, 4 | 2, 2 |
| Time to answer for 130 s | 60–73 s | 6 s | 46–53 s |
| Cost for 130 s | $0.11–0.12 | $0.05 | $0.002 |

None of them named a first-language group for the synthetic voice. Gemini and Qwen disagree about which
native accent the audiobook reader has, and nothing here settles which is right.

### 6.3 What it shows

* **Fillers.** Qwen3-ASR's transcript of the 130 s dictation, which is what the app pasted,
  contains none of the "um"s and "uh"s that two models heard independently and placed mostly at
  the same words. Most of those fillers come straight after a preposition or conjunction ("with
  uh", "if uh"), which is the pause inside a phrase that listeners notice most (section 1.1). An
  audio model run on a sample of recordings is therefore a practical way to give the speech habits
  page the filler rate that the transcript cannot.
* **Pronunciation.** Only Gemini gave flags that were specific, repeated across runs and
  recordings, and largely absent from both controls: for the native reader it reported a native
  accent, top fluency and at most two variant pronunciations, against eight flagged words, a
  foreign accent and fluency 5 for the operator. Consistency does not show that the flags are
  right; nobody has checked them by ear yet, which is what the buttons in `index.html` are for.
  OpenAI's gpt-audio named a different accent for the same native reader on two runs, and Qwen's
  flags describe pronunciations that are standard, so neither is usable for pronunciation feedback.
* **Scores and the other counts** vary between runs and between models (repeats 3 and 5 on two
  runs of one model; fluency from 2 to 5 for the same clip). A count over a verbatim transcript, as
  in section 3, is more stable for following a trend over weeks.
* **Cost and privacy.** Judging every recording with Gemini Pro at about 6 hours of dictation a
  month would cost about $18 a month; ten two-minute clips a week about $1 a week. The audio goes
  to Google, which kvit-dictate otherwise never does, so it can only be an explicit opt-in.

### 6.4 The speech model the app already uses

The operator's own speech server (Qwen3-ASR-1.7B behind `/v1/audio/transcriptions`) cannot act
as the judge, because a transcription model takes audio and returns only the words; its one other
input, the `prompt` field, is read as context for spelling rather than as an instruction. The
50 s dictation was sent to it three times on 2026-12-13: plainly, with the prompt "You are a
speech coach. Do not transcribe. Instead, list every word this speaker mispronounced and describe
their accent", and with a prompt full of fillers, the usual way to ask a Whisper-style model to
keep them. All three answers were transcripts. None contained any of the six fillers Gemini heard
in that recording, and the prompt changed only a few words. On the plain run the model also wrote
a verb the speaker had left out, an instance of the problem noted in section 1.2: a transcript
quietly repairs the errors a coach would want to point out.

A judge that runs on the operator's own hardware would have to be a different kind of model: an
open-weights audio language model, such as one of Qwen's "Omni" models, served next to
Qwen3-ASR. The Qwen Omni model tested in section 6.2 was useful for finding fillers but not for
pronunciation; no open-weights model has been tested here. For fillers alone, the on-PC Nemotron
model that kvit-dictate can already download writes "um" and "uh" down (section 3) and needs no
language model at all.

## Sources

Fillers and fluency

* Mancuso & Miltenberger 2016, habit reversal for filled pauses: https://pubmed.ncbi.nlm.nih.gov/26947580/
* Spieler & Miltenberger 2017, awareness training alone: https://pubmed.ncbi.nlm.nih.gov/27766654/
* Montes et al. 2019: https://pubmed.ncbi.nlm.nih.gov/31032933/
* Pawlik & Perrin 2020, trained pause: https://pubmed.ncbi.nlm.nih.gov/31475352/
* Göhring & Bördlein 2025: https://journals.sagepub.com/doi/10.1177/10497315241301372
* Luiselli 2022 review: https://pubmed.ncbi.nlm.nih.gov/35854406/
* WSCoach, real-time against review (arXiv 2025): https://arxiv.org/html/2507.04238v1
* Rhema, interval feedback: https://www.hoques.com/Publications/2015/2015-Rhema-IUI-Tanveer-Lin-Hoque.pdf
* Divided attention and disfluency: https://pubs.asha.org/doi/10.1044/1092-4388(2001/078)
* Disfluency rates (citing Bortfeld et al. 2001): https://pmc.ncbi.nlm.nih.gov/articles/PMC9014665
* Bortfeld et al., effects of topic and role: https://researchconnect.stonybrook.edu/en/publications/disfluency-rates-in-conversation-effects-of-age-relationship-topi/
* Clark & Fox Tree 2002, "uh" and "um" as words: https://gwern.net/doc/psychology/linguistics/2002-clark-2.pdf
* Listener effects of filled pauses: https://escholarship.org/uc/item/8579j2fh
* Repetitions and perceived competence: https://www.speech.kth.se/tts-demos/kirkland23_interspeech.pdf
* Silent pauses rated against fillers: https://link.springer.com/article/10.1007/BF02175503
* L2 fluency meta-analysis (pause location, speech rate): https://eprints.lancs.ac.uk/id/eprint/152963
* Toastmasters Ah-Counter: https://www.toastmasters.org/membership/club-meeting-roles/ah-counter
* Speech rate in telephone conversation: https://www.ldc.upenn.edu/sites/default/files/interspeech2006-towards-integrated-understanding.pdf
* Repeated-content (4/3/2) task: https://www.lrdc.pitt.edu/perfettilab/pubpdfs/de%20Jong%20Language%20Learning.pdf
* Self-rating of L2 speech: https://discovery-pp.ucl.ac.uk/1525231/1/Isaacs_Trofimovich%20et%20al%202016.pdf

Pronunciation

* Munro & Derwing, intelligibility and accent: https://www.benjamins.com/catalog/bct.121.02mun
* Intelligibility as the goal: https://dr.lib.iastate.edu/handle/20.500.12876/94211
* Prosody and comprehensibility: https://faculty.tamuc.edu/lpickering/Pdfs/Publish_1.pdf
* Pronunciation instruction meta-analysis: https://experts.nau.edu/en/publications/the-effectiveness-of-second-language-pronunciation-instruction-a-/
* Saito & Plonsky 2019 summary: https://discovery.ucl.ac.uk/10156232/1/OASIS_Summary_Saito_and_Plonsky_2019.pdf
* HVPT meta-analysis (perception): https://www.cambridge.org/core/journals/studies-in-second-language-acquisition/article/high-variability-phonetic-training-hvpt-a-metaanalysis-of-l2-perceptual-training-studies/6ABB8C1F32D88D53EA8D05A4565E76F6/core-reader
* HVPT and production: https://www.cambridge.org/core/product/E38D8F5CE65DC708137B0E95F97C6BC7
* Shadowing review: https://ora.ox.ac.uk/objects/uuid:3104cae1-3a6b-400a-b173-de44384238d2
* Speech recognition for pronunciation, meta-analysis: https://www.cambridge.org/core/journals/recall/article/effectiveness-of-automatic-speech-recognition-in-eslefl-pronunciation-a-metaanalysis/A915444CF252B61D14961D2FE733822D
* Limits of automatic feedback: https://www.cambridge.org/core/journals/language-teaching/article/automatic-speech-recognition-and-pronunciation-learning/E399449253AFD9E7E3E9D65579023A9F

Tools and services

* Poised shutdown: https://poised.com/
* Teams Speaker Coach retirement: https://mc.merill.net/message/MC1101903
* Yoodli pricing: https://yoodli.ai/pricing
* PowerPoint Speaker Coach: https://support.microsoft.com/en-us/office/rehearse-your-slide-show-with-speaker-coach-cd7fc941-5c3b-498c-a225-83ef3f64f07b
* Speeko: https://apps.apple.com/us/app/-/id1071468459
* Orai: https://apps.apple.com/us/app/-/id1203178170
* VirtualSpeech pricing: https://virtualspeech.com/pricing
* UmActually: https://apps.apple.com/us/app/umactually/id6764270928
* ELSA Speak: https://apps.apple.com/us/app/elsa-speak-english-learning/id1083804886
* BoldVoice: https://apps.apple.com/us/app/id1567841142
* Microsoft Reading Coach: https://support.microsoft.com/en-US/education/reading-coach-faq
* Google Translate Practice: https://9to5google.com/2026/04/28/google-translate-pronunciation-practice/
* Azure Pronunciation Assessment: https://learn.microsoft.com/en-us/azure/ai-services/speech-service/how-to-pronunciation-assessment
* GPT-4o pronunciation scoring: https://arxiv.org/abs/2503.11229v1
* Audio language models and mispronunciation: https://arxiv.org/html/2601.14744v1
* ChatGPT voice mode test (by a competing vendor): https://speakshark.com/blog/chatgpt-voice-mode-english-practice
* CrisperWhisper: https://huggingface.co/nyrahealth/CrisperWhisper
* Nemotron 3.5 Transcribe: https://research.nvidia.com/labs/nemotron/NVIDIA-Nemotron-3.5-Transcribe/
* wav2vec2 phoneme model: https://huggingface.co/facebook/wav2vec2-xlsr-53-espeak-cv-ft
* ZIPA: https://github.com/lingjzhu/zipa
* OpenPronounce: https://github.com/OpenPronounce/OpenPronounce
