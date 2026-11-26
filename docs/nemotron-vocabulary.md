# Giving the Nemotron model your vocabulary

2026-11-26. The question: under **This PC**, the app runs NVIDIA's Nemotron Speech Streaming
0.6B (English) and ignores the vocabulary list (`src/asrd/backend_nemotron.cpp`,
`NemotronBackend::set_context`). Can it use the list, and at what cost?

The list on Aorus has nine terms: `kvit-ui`, `kvit-hub`, `kvit-stow`, `kvit-notes`,
`kvit-works`, `kvit-dictate`, `piperd`, `heic`, `jpeg`. Most are invented names, which no model
has heard in training. That is the case vocabulary help exists for, and the hardest one.

## 1. Why it is ignored today

The app decodes with Microsoft's onnxruntime-genai 0.20, which runs the model's whole decoding
loop inside one call (`OgaGenerator_GenerateNextToken`). For this kind of model
(`nemotron_speech`, an RNN-T transducer) that loop computes the scores and picks the best token
itself, with no point where a caller can change the scores:

* there is no hotword, bias or boost option in its code;
* the only decoding settings are `search.blank_penalty` and `model.max_symbols_per_step` in
  `genai_config.json`;
* `OgaGenerator_GetLogits` / `SetLogits` do not apply to transducer models.

So nothing can be added on the app's side while onnxruntime-genai does the decoding.
*Caveat:* the upstream repository answered 404 on the day of research; this was read from a
mirror at `0.20.0-dev`, three days before the 0.20.0 release, so current upstream is unchecked.

## 2. The options

| | What it is | Gain | Cost | Risk |
|---|---|---|---|---|
| **A. Fix the text afterwards** | Match the recognised text against the list and replace near-misses: spacing and case (`kvit ui` → `kvit-ui`, `JPEG` → `jpeg`), plus a "heard as" spelling the user can add per term (`quit hub` → `kvit-hub`). In the helper, where the list already arrives. | Fixes what the model gets *nearly* right, on every backend. | Small: a few days. No speed cost. | A word that is also a real word (`quit`) must only be replaced where the user said so. Cannot fix a term the model hears as something unrelated. |
| **B. Boost during decoding** | Stop using onnxruntime-genai's loop; run the model's three files (`encoder.onnx`, `decoder.onnx`, `joint.onnx`) with plain ONNX Runtime and add a bonus to the tokens of a term while it is being spelled, as NVIDIA NeMo's phrase boosting does. Works with the current fast (greedy) decoding. | NeMo's paper (TurboBias, arXiv 2508.07014): keyword accuracy (F-score) 42.5 → 70.4 with greedy decoding, overall word error 12.8 % → 10.7 %, about 4 % slower. | Large: port the streaming state, the audio front end and the step loop (about 150 lines in onnxruntime-genai), then the boosting. About a week, plus checking that speed and text match today's. | Getting the int4 export's caches exactly right. A boost that is too strong inserts terms that were not said. |
| **C. Switch runtime to sherpa-onnx** | sherpa-onnx 2.0+ has Nemotron streaming with hotwords, using its own model export (int8, 560 ms chunks) and beam search. | Beam search with boosting did best in the paper (F-score 82.9). | New dependency and a different model download; beam search runs the decoder and joint several times per step (the encoder, the big part, does not change). | Larger change to packaging and download; speed on this CPU unmeasured. |
| **D. Ask Microsoft** | A biasing hook in onnxruntime-genai. | Would make B small. | Not in our hands. | No date. |

Not applicable: NVIDIA's CTC word spotter needs a CTC head this model does not have, and NVIDIA's
hosted service (NIM) boosts words only server-side and only words already in its vocabulary.

## 3. Recommendation

1. **Measure first.** Run Nemotron over the sessions on `H:\kvit-corpus` where you said these
   terms (found through Qwen's text, which had the list) and record what it writes for each. That
   says which option is needed: if it writes `kvit ui` or `quit ui`, A is enough; if it writes
   something unrelated, only B or C can help.
2. **Then A**, which helps every backend and costs no speed.
3. **B if A is not enough**, keeping the model files we already download.

## Sources

* onnxruntime-genai: `src/models/nemotron_speech.cpp`, `src/decoding/transducer_decoding_strategy.cpp`
  (read in the mirror github.com/amd-mingw/onnxruntime-genai).
* NeMo word boosting: https://docs.nvidia.com/nemo/speech/latest/asr/asr_customization/word_boosting.html
* TurboBias: https://arxiv.org/abs/2508.07014
* sherpa-onnx hotwords: https://github.com/k2-fsa/sherpa-onnx (v1.12.22 added Nemotron, v2.0.0
  hotwords for streaming NeMo transducers); greedy search has none.
* Model card: https://huggingface.co/nvidia/nemotron-speech-streaming-en-0.6b (1024-token
  SentencePiece vocabulary, pure RNN-T, nothing about boosting).
* A small worked example of boosting inside a greedy RNN-T loop:
  https://docs.rs/crate/gigastt-core/2.3.0/source/src/inference/bias.rs
