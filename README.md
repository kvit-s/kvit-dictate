# Kvit Dictate

Kvit Dictate is a free, open-source Windows app for writing by voice.
Dictate an email or a prompt for an AI agent, then edit the text beside
the cursor. English dictation works offline without a GPU or an account.

[Features and examples on kvit.app](https://kvit.app/dictate) · [Full feature list](docs/features.md)

## Windows installation

Use an x64 PC running **Windows 11** or **Windows 10 version 1809 or later**.
For offline voice dictation, you'll need a microphone and about 1 GB of free space.

Choose a download under **Assets** on the [latest GitHub release](https://github.com/kvit-s/kvit-dictate/releases/latest).

- **Installer** — Run the file ending in `-setup.exe`, install for the current
  user and start Kvit Dictate.
- **Portable ZIP** — Extract the file ending in `-win-x64.zip` and run
  `kvit-dictate.exe` from the extracted folder.

Both versions share settings and models. The app is unsigned, so Windows may
warn you or block installation. Keep Windows protections enabled.
If you choose lip reading in Settings, the app downloads the separate
`-lips-x64.zip` file automatically.

## First dictation

For offline voice dictation, follow these steps. If you use a
[speech service or webcam](#other-ways-to-dictate), skip the speech model download.

1. In **Settings**, leave **On this PC** selected. Choose **Download speech model**
   (728 MB) and keep Settings open until the download finishes.
2. Select your microphone. Choose **Check microphone** and speak to see the
   input level, then choose **OK**.
3. Click where you want to type, press **Win+Y** once and speak. Click the
   preview to pause and edit. Press **Win+Y** to resume.
4. Press **Enter** to insert the text or **Esc** to discard it. In a chat,
   a second Enter may send the message.

To reopen Settings, right-click the Kvit Dictate icon by the clock.

## Other ways to dictate

- Choose **A speech service** and [enter your provider's details](docs/setup.md#optional-speech-service).
  Your provider receives your audio and vocabulary hints.
- For [experimental lip reading](docs/lip-reading.md), open **Settings → Lip reading**.
  Choose **Download lip reading** (about 1.77 GB for the reader and both models), select your webcam and choose
  **OK**. Press **Win+J**, mouth a sentence and pause. The microphone stays off.
  See [examples and accuracy results on the Kvit blog](https://blog.kvit.app/posts/webcam-lip-reading/).

## Privacy and removal

Local dictation keeps your audio and video on your PC. Recordings, text recovery
and diagnostic logs are off by default. Dictate normally pastes through the
clipboard, so other clipboard tools may see the text.

If you uninstall through Windows Settings, you keep your models and data
by default.

[Privacy and saved files](docs/setup.md#privacy) · [Troubleshooting](docs/setup.md#troubleshooting) · [Updates and removal](docs/setup.md#updates-and-removal)

## Licensing

The Windows client uses [MPL-2.0](LICENSE). The protocol, reference server
and benchmarks use [Apache-2.0](LICENSE-APACHE).

[Third-party notices](THIRD-PARTY-NOTICES.md) · [Building and contributing](CONTRIBUTING.md)
