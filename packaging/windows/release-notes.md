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

## Optional lip reading

Choose **Settings → Lip reading → Download lip reading**. Dictate gets the
`-lips-x64.zip` file automatically. If you used lip reading with Python,
choose Download once to get the native reader. Dictate reuses both models
and keeps your personal sessions. The installer offers to remove the old private
copy of Python. Silent updates remove it after installation succeeds.

## Upgrades

Finish dictating before upgrading. Run the installer over the existing installation,
or replace the extracted ZIP folder. Both use the same Windows profile data.
Dictation opens in the editable preview beside the cursor, even if you previously
chose live typing, timed batches or a hidden preview.

See the bundled `README.md` for privacy and removal details. For speech services,
read `docs/setup.md`. The release includes `SHA256SUMS.txt` for all three downloads.
