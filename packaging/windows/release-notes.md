## Changes in 1.0.3

- **Lip reading no longer uses Python.** The first download is about 1.77 GB,
  down from about 2 GB. If you already use lip reading, open **Settings → Lip
  reading** after upgrading and choose **Download lip reading** once. The shortcut
  stays off until you do. Dictate downloads only the new reader (about 113 MB) and
  keeps your models, recordings and fine-tuning.
- **You can choose how each app receives text.** Open **Settings → Advanced
  settings → Typing → Rules for particular apps**. Pick an open window or enter the
  app's filename, then choose to paste, type with simulated keys or turn off
  dictation in that app.
- **Uninstalling now deletes your data if you ask it to.** In earlier versions, the files
  stayed even if you chose to delete them. The uninstaller also asks a second time
  before it deletes fine-tuned lip reading models.

## Windows installation

Kvit Dictate runs on x64 Windows 10 version 1809 or later and Windows 11.
For voice dictation with the local English model, you need a microphone and
internet access for the initial 728 MB download. The model runs on the CPU.

1. Download the **setup.exe** file under Assets. For portable use, extract the
   **win-x64.zip** file and open `kvit-dictate.exe`. This build is unsigned. Windows may warn
   you or block it. Keep Windows protections enabled.
2. On first launch, leave **On this PC** selected and choose **Download speech model**.
   Keep Settings open. You can use **Check microphone** to see the input
   level without saving or sending audio. Once the download finishes, choose **OK**.
3. Click in an empty document, press **Win+Y** once and speak. Press **Enter** to
   insert the text or **Esc** to discard it. In chat, check the text before pressing
   Enter again.

If Windows has no active window or the microphone cannot open, Kvit Dictate
leaves typing in your application. Press **Esc** to cancel an active dictation
and release the keyboard immediately.

## Lip reading (experimental)

If you don't want to be heard, Kvit Dictate can read your lips from a webcam
while the microphone stays off. It makes more mistakes than voice dictation,
and it works best with good light on your face.

1. Open **Settings → Lip reading** and choose **Download lip reading**
   (about 1.77 GB, once). You don't need a graphics card. Dictate gets the
   **lips-x64.zip** file under Assets by itself.
2. Select your webcam and choose **OK**.
3. Click where you want the text, press **Win+J** and say a sentence. Rest your
   lips for a second, and the text appears in the preview. Press **Enter** to
   insert it or **Esc** to discard it.

For fewer mistakes, choose **Fine-tune** on the same page and record 80 short
sentences. The video is processed on your PC.

[Lip reading guide](https://github.com/kvit-s/kvit-dictate/blob/v1.0.3/docs/lip-reading.md)

## Upgrades

Finish dictating before upgrading. Run the installer over the existing installation,
or replace the extracted ZIP folder. Both use the same Windows profile data.

If an earlier version installed its own copy of Python for lip reading, the
installer offers to remove it. An update started from inside the app removes it
without asking. Neither one changes a Python you installed yourself.

See the bundled `README.md` for privacy and removal details. For speech services,
read `docs/setup.md`. The release includes `SHA256SUMS.txt` for all three downloads.
