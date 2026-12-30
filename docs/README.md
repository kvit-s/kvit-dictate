# Kvit Dictate documentation

## Windows

- [Installation and first dictation](../README.md)
- [Offline voice dictation, speech services and microphone setup](setup.md)
- [Lip reading and fine-tuning](lip-reading.md)
- [Privacy and saved files](setup.md#privacy), [webcam recordings](webcam-dictation.md) and [troubleshooting](setup.md#troubleshooting)
- [Windows features by task](features.md)

## Development

The Windows app starts `kvit-asrd.exe` for voice dictation. This program runs
the English model locally or sends audio to the selected speech service.
For lip reading, the app runs a separate Python program on the same PC.
In both cases, you can edit the text before the app inserts it.

- [Build, test and release instructions](../CONTRIBUTING.md) and [contributor agreement](cla.md)
- [Speech protocol](protocol.md), [example server](examples/minimal_server.py) and [Python reference server](../server/README.md)
- [Preview editing](editing.md) and [text cleanup](normalizer.md)
- [Text insertion tests by application](supported-targets.md)
- [Speech model benchmarks](../bench/README.md) and [candidate models](../bench/CANDIDATES.md)
- [Proposed macOS and Linux clients](mac-linux-porting.md)

Older design notes and code comments refer to sections of plans kept in Git
history. To find an earlier version of a file, run `git log -- <filename>`
from the project root.
