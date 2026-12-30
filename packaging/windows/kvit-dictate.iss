; This Source Code Form is subject to the terms of the Mozilla Public
; License, v. 2.0. If a copy of the MPL was not distributed with this
; file, You can obtain one at https://mozilla.org/MPL/2.0/.
;
; Inno Setup script for the kvit-dictate per-user Windows installer (release-plan.md §3).
;
; Driven by packaging/windows/build-release.ps1, which builds, stages and passes the version.
; By hand:
;   iscc /DKvitVersion=1.0.0 /DStageDir=<stage> /DOutputDir=<dist> kvit-dictate.iss
;
; ─── Why per-user, and why that is not a detail ─────────────────────────────────────────────
;
; PrivilegesRequired=lowest installs into %LOCALAPPDATA%\Programs with no UAC prompt. That is a
; deliberate first impression: the first thing this application does after installation is
; register a global low-level keyboard hook, and an elevation prompt on top of that is precisely
; the wrong opening move for a tool asking to be trusted with every keystroke. plan.md §1.7 also
; makes an elevated *target* an unsupported state — the app refuses to type into one — so a
; per-machine, elevated install would be inconsistent with the program's own posture.
;
; ─── Not signed, and the consequence is stated rather than hidden ───────────────────────────
;
; release-plan.md §4 calls signing the largest risk in the release, and no certificate exists
; yet. An unsigned installer that lays down a program which hooks the keyboard and synthesises
; input will earn a SmartScreen "Windows protected your PC" screen, and may be quarantined
; outright. Nothing in this script pretends otherwise: there is no SignTool directive, and the
; first wizard page says what the program does before an antivirus gets to say it (§4 item 5).

#ifndef KvitVersion
  #error KvitVersion must be defined (pass /DKvitVersion=...)
#endif
#ifndef StageDir
  #error StageDir must be defined (pass /DStageDir=... the tree to install)
#endif
#ifndef OutputDir
  #define OutputDir "."
#endif

#ifndef KvitDisplayVersion
  #define KvitDisplayVersion KvitVersion
#endif

[Setup]
; A fixed AppId ties every version together as one product, so an upgrade replaces the previous
; install rather than sitting beside it, and the uninstaller can find what it installed.
; **Never change it.**
AppId={{4E1C9A67-2D3B-4F81-9A0E-7C6B5D48E210}
AppName=kvit-dictate
AppVersion={#KvitDisplayVersion}
AppVerName=kvit-dictate {#KvitDisplayVersion}
AppPublisher=Kvit
AppPublisherURL=https://github.com/kvit-s/kvit-dictate
AppSupportURL=https://github.com/kvit-s/kvit-dictate/issues
AppUpdatesURL=https://github.com/kvit-s/kvit-dictate/releases
DefaultDirName={autopf}\kvit-dictate
DefaultGroupName=kvit-dictate
UninstallDisplayIcon={app}\kvit-dictate.exe
UninstallDisplayName=kvit-dictate {#KvitDisplayVersion}
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
WizardStyle=modern
Compression=lzma2/max
SolidCompression=yes
OutputDir={#OutputDir}
OutputBaseFilename=kvit-dictate-{#KvitVersion}-setup
SetupIconFile=kvit-dictate.ico
LicenseFile={#StageDir}\LICENSE
; Shown on the "ready to install" page, and on purpose: see §4 item 5. A tool that reads every
; keystroke to find its hotkey and types into other applications should say so itself, before
; the user's antivirus says something less accurate.
InfoBeforeFile=disclosure.txt
ChangesEnvironment=no
; force, not yes. The Restart Manager cannot ask kvit-dictate to close: its only window is a
; message-only one, which receives no WM_QUERYENDSESSION, so with `yes` an upgrade over a running
; copy waited 30 s, failed with "some applications could not be shut down" and rolled back. With
; `force` it ends the process after that wait instead (its child processes go with it — they are
; in a kill-on-close job). The in-app updater never gets that far: it quits first, and
; InitializeSetup below waits for it (/WAITPID).
CloseApplications=force
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "removeoldpython"; Description: "Remove Dictate's old Python copy. Keep fine-tuned models and recordings."; GroupDescription: "Lip reading"; Check: OldPythonFound
; Manage launch at sign-in in Settings. Upgrades keep the existing Run entry.

[InstallDelete]
; The Windows speech helper of releases up to 2026-11: removed, with the Windows speech model it
; drove, when "This PC" moved to Nemotron. An upgrade would otherwise leave ~200 MB of it behind.
Type: filesandordirs; Name: "{app}\kvit-speech"
; Retire the bundled scripts. Personal sessions and models are outside the app directory.
Type: filesandordirs; Name: "{app}\lips\hush"
Type: filesandordirs; Name: "{app}\lips\pipelines"
Type: filesandordirs; Name: "{app}\lips\__pycache__"
Type: files; Name: "{app}\lips\worker.py"
Type: files; Name: "{app}\lips\reading.py"
Type: files; Name: "{app}\lips\session.py"
Type: files; Name: "{app}\lips\takes.py"
Type: files; Name: "{app}\lips\metrics.py"
Type: files; Name: "{app}\lips\sentences.txt"
Type: files; Name: "{app}\lips\LICENSE"

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion

[Icons]
Name: "{group}\kvit-dictate"; Filename: "{app}\kvit-dictate.exe"
Name: "{group}\Speech recognition setup (docs)"; Filename: "{app}\docs\setup.md"
Name: "{group}\{cm:UninstallProgram,kvit-dictate}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\kvit-dictate"; Filename: "{app}\kvit-dictate.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\kvit-dictate.exe"; Description: "{cm:LaunchProgram,kvit-dictate}"; \
    Flags: nowait postinstall skipifsilent
; The in-app updater (src/updater.h) runs this silently with /RELAUNCH=1, and the app it closed
; comes back when the install is done. As the original user, because an all-users install runs
; elevated and the app must not: plan.md §1.7 treats an elevated kvit-dictate as unsupported.
Filename: "{app}\kvit-dictate.exe"; Flags: nowait runasoriginaluser; Check: RelaunchAfterInstall

[Code]
const
  SYNCHRONIZE = $00100000;

var
  RemoveData: Boolean;
  Relaunched: Boolean;

function OpenProcess(dwDesiredAccess: Cardinal; bInheritHandle: Boolean;
  dwProcessId: Cardinal): THandle;
  external 'OpenProcess@kernel32.dll stdcall';
function WaitForSingleObject(hHandle: THandle; dwMilliseconds: Cardinal): Cardinal;
  external 'WaitForSingleObject@kernel32.dll stdcall';
function CloseHandle(hObject: THandle): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';

// ─── The in-app updater's two parameters (src/updater.h) ────────────────────────────────────
//
//   /WAITPID=<pid>   the kvit-dictate that started this installer and is now quitting. Waited
//                    for before anything else happens, so no file is replaced while it runs.
//   /RELAUNCH=1      start kvit-dictate again afterwards — the new version when the install
//                    worked, the old one when it was cancelled or failed and rolled back.

function RelaunchRequested(): Boolean;
begin
  Result := ExpandConstant('{param:RELAUNCH|0}') = '1';
end;

function LipDataFolder(): String;
begin
  Result := ExpandConstant('{localappdata}\kvit-dictate\lips');
end;

#include "lip-cleanup.iss"

function RelaunchAfterInstall(): Boolean;
begin
  Result := RelaunchRequested();
  if Result then Relaunched := True;
end;

function InitializeSetup(): Boolean;
var
  Pid: Integer;
  Process: THandle;
begin
  Result := True;
  Relaunched := False;
  Pid := StrToIntDef(ExpandConstant('{param:WAITPID|0}'), 0);
  if Pid > 0 then
  begin
    Process := OpenProcess(SYNCHRONIZE, False, Pid);
    if Process <> 0 then
    begin
      Log(Format('Waiting up to 30 s for kvit-dictate (pid %d) to exit', [Pid]));
      // Bounded: if it is somehow still there, CloseApplications=force deals with it.
      if WaitForSingleObject(Process, 30000) <> 0 then
        Log('It had not exited; leaving it to the Restart Manager');
      CloseHandle(Process);
    end;
  end;
end;

procedure DeinitializeSetup();
var
  Exe: String;
  ResultCode: Integer;
begin
  // Cancelled, or failed and rolled back: the updater already quit, so put the old version back
  // on the tray rather than leave the user with no dictation and no explanation.
  if RelaunchRequested() and not Relaunched then
  begin
    Exe := '';
    try
      Exe := ExpandConstant('{app}\kvit-dictate.exe');
    except
      Exe := '';
    end;
    if (Exe <> '') and FileExists(Exe) then
      ExecAsOriginalUser(Exe, '', '', SW_SHOWNORMAL, ewNoWait, ResultCode);
  end;
end;

// The startup checkbox can be changed after installation. Only remove an
// entry that still points at this installation, leaving a ZIP copy alone.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Command: String;
  RunKey: String;
  Folder: String;
begin
  if CurUninstallStep = usUninstall then
  begin
    RunKey := 'Software\Microsoft\Windows\CurrentVersion\Run';
    if RegQueryStringValue(HKCU, RunKey, 'kvit-dictate', Command) then
      if CompareText(Command, ExpandConstant('"{app}\kvit-dictate.exe"')) = 0 then
        RegDeleteValue(HKCU, RunKey, 'kvit-dictate');
  end;
  // Inno evaluates [UninstallDelete] checks at install time. Only the
  // uninstaller knows the answer to the data removal question.
  if (CurUninstallStep = usPostUninstall) and RemoveData then
  begin
    Folder := ExpandConstant('{localappdata}\kvit-dictate');
    if DirExists(Folder) then
    begin
      if (FileAttributes(Folder) and $400) = 0 then
        DelTree(Folder, True, True, True);
      if DirExists(Folder) then
        SuppressibleMsgBox('Windows could not remove all Kvit Dictate data from ' + Folder + '.',
          mbInformation, MB_OK, IDOK);
    end;
  end;
end;

function HasPersonalModel(): Boolean;
var
  Sessions: String;
  Entry: TFindRec;
begin
  Result := False;
  Sessions := ExpandConstant('{localappdata}\kvit-dictate\lips\sessions');
  if not FindFirst(Sessions + '\*', Entry) then Exit;
  try
    repeat
      if (Entry.Name <> '.') and (Entry.Name <> '..') and
         ((Entry.Attributes and FILE_ATTRIBUTE_DIRECTORY) <> 0) and
         FileExists(Sessions + '\' + Entry.Name + '\personal.pt') then
      begin
        Result := True;
        Exit;
      end;
    until not FindNext(Entry);
  finally
    FindClose(Entry);
  end;
end;

function InitializeUninstall(): Boolean;
begin
  Result := True;
  RemoveData := False;
  if DirExists(ExpandConstant('{localappdata}\kvit-dictate')) then
  begin
    RemoveData := SuppressibleMsgBox(
      'Also delete all Kvit Dictate data in this folder?' + #13#10#13#10 +
      ExpandConstant('{localappdata}\kvit-dictate') + #13#10#13#10 +
      'Yes deletes everything in this folder, including your fine-tuned models, training results, '
      + 'recordings, saved text, settings, logs, downloaded models and lip reader.' + #13#10#13#10 +
      'No keeps this data. Files outside this folder stay in place either way.',
      mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES;
    if RemoveData and HasPersonalModel() then
      RemoveData := SuppressibleMsgBox(
        'Permanently delete your fine-tuned models and all other Kvit Dictate data in this folder?'
        + #13#10#13#10 + ExpandConstant('{localappdata}\kvit-dictate') + #13#10#13#10 +
        'This cannot be undone. Choose No to keep all your data and continue uninstalling.',
        mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES;
  end;
end;
