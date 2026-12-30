// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// This is the private embeddable distribution from earlier lip reading downloads.
// Never look for Python on PATH, in the registry or elsewhere on the computer.
function FileAttributes(Name: String): Cardinal;
  external 'GetFileAttributesW@kernel32.dll stdcall';

function OldPythonFound(): Boolean;
var
  Lips, Runtime: String;
begin
  Lips := LipDataFolder();
  Runtime := Lips + '\runtime';
  Result := (not IsAdminInstallMode) and
            ((FileAttributes(ExtractFileDir(Lips)) and $400) = 0) and
            ((FileAttributes(Lips) and $400) = 0) and
            ((FileAttributes(Runtime) and $400) = 0) and
            FileExists(Runtime + '\python.exe') and
            FileExists(Runtime + '\python312.zip') and
            FileExists(Runtime + '\python312._pth');
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  // Wait until the new app is installed. A canceled update still needs the old runtime.
  if CurStep <> ssPostInstall then Exit;
  if not OldPythonFound() then Exit;
  if not ((WizardSilent and RelaunchRequested()) or WizardIsTaskSelected('removeoldpython')) then Exit;
  if not DelTree(LipDataFolder() + '\runtime', True, True, True) then
    Log('Could not remove all the files from the old private Python installation.');
end;
