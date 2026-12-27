# UploadToS3 2.1

Deploy runtime/ next to UploadToS3.exe. The transfer helper targets .NET
Framework 4.8 and uses the official AWS SDK for S3. Rebuilding also requires
the .NET SDK, the net48 targeting pack and NuGet restore. The signed Explorer
package remains unchanged.

Use an HTTPS S3 endpoint with a valid certificate. No automatic HTTP fallback.
Create a local `s5cmdconfig.txt` alongside the executable with your
`endpoint_url` and `bucket`. The app also accepts `public_base_url` and `region`.
Keep this file and your credentials outside version control.
Optional settings for upload batching, verification and resume:

```ini
batch_small_files=true
verify_after_upload=true
resume_large_files=true
resume_threshold_mib=512
resume_part_mib=32
```

With overwrite=replace, groups of 8 to 128 consecutive files up to 1 MiB
use up to six parallel PUTs in one helper. Successful entries are journaled for
retry during a batch. Other overwrite policies use the existing s5cmd checks.
Ordinary transfers use s5cmd. Verification checks remote length via HEAD.
A missing verify_after_upload setting defaults to false. Multipart always checks size.

For replace mode, cancel and select the same unchanged large file at the
same destination to resume. Retry Failed works too. Completed parts are recorded
under %LOCALAPPDATA%\\UploadToS3 and checked against the local file on resume.
The helper uses one part at a time (5 to 256 MiB, at most 10000 parts).
If the server expires the upload, a new one starts. Changes to path, timestamp,
size, endpoint, bucket, key, ACL or part size start a new session. Configure an
incomplete multipart lifecycle rule on the server to expire abandoned parts.
Full-file verification beyond byte length is not performed automatically.

Run --setup-credentials to migrate a single default AWS profile to DPAPI.
Back up keys separately first. After confirmation and round-trip validation
the original INI is deleted. The .ini.dpapi file takes precedence and is tied
to your Windows account. Child processes receive keys via their environment.
To revert, restore the original INI and move the encrypted file away.


Small native Windows uploader with a top-level Windows 11 Explorer context-menu
command. `s5cmd.exe` remains the transfer engine.

## Use

Keep `UploadToS3.exe`, `s5cmd.exe`, `s5cmdconfig.txt`, and
`s5cmd-credentials.ini` together in a stable directory. Do not move the directory
after installing the menu without reinstalling its registration.

```powershell
.\UploadToS3.exe --install
.\UploadToS3.exe "C:\path\file.txt" "C:\path\folder"
.\UploadToS3.exe --uninstall
```

Version 2.1 embeds a signed identity package and public certificate. Installation
uses Windows PowerShell, with elevation for machine-wide TrustedPeople changes.
The SDK is only used during development. Explorer receives a refresh notification.
If necessary restart Explorer manually. Run --uninstall with the same EXE before
moving the folder or replacing the build with one using a different certificate.
Use --diagnose for an offline configuration, s5cmd version and registration check.
Use --version for version information and --history for successful links.
Logs and history.txt live under %LOCALAPPDATA%\\UploadToS3. Each rotates at
2 MiB with one previous copy. Treat link history and logs as private.

Optional s5cmdconfig.txt settings with their defaults

```ini
stall_timeout_seconds=120
finalize_timeout_seconds=600
overwrite=replace
```

Timeouts accept 1 through 86400 seconds. The skip and rename policies require
object HEAD access. Rename tries suffixes _1 through _99. Both use --no-clobber
as a secondary check. Concurrent writers can race these checks. Use server-side
versioning if you need recovery. Retry Failed starts a fresh batch for unfinished
entries with the original keys and settings. Previously successful links stay in
history. Overall progress is byte weighted. Minimized windows request a Windows
notification at completion and keep results available when restored.

Folder contents are scanned recursively, preserving the selected folder name.
Files upload one at a time. By default the app adds `cp --show-progress` without
forcing multipart concurrency or part size. Optional `s5cmd_concurrency` and
`s5cmd_part_size` settings in `s5cmdconfig.txt` remain supported. Glob-like
filenames, such as `report[1].txt`, use `--raw` so only the exact file is uploaded.
Spaces and percent characters in object keys retain the existing underscore
normalization; copied public links correctly escape other special characters.

## Results And Cancellation

- Cancel also works between filesystem operations during folder scanning.
- Duplicate upload launches are blocked while a batch is running.
- The batch stops on its first error; it does not retry or continue automatically.
- Results show uploaded, interrupted, and unattempted file counts.
- Successful links are copied on the UI thread. A clipboard failure is reported
  accurately, and Copy Links lets you try again without uploading again.
- The dark results window displays errors and links inline. Open Log opens
  `UploadToS3.runtime.log` in your associated editor, falling back to Notepad.
- Finishing a batch releases the upload lock even if its results window remains
  open. Use Close to dismiss that window.

Uploads time out after two minutes without advancing reported transfer bytes or
fractional percentage. Repeated progress redraws and CPU activity are not evidence
of transfer progress. Reported 100% enters a separate server-confirmation phase,
with a ten-minute deadline. The GUI only treats a successful s5cmd exit as a
completed upload. A failed, interrupted, or timed-out object may already exist at
the destination; check before retrying. Cancellation forcibly stops s5cmd and
does not guarantee cleanup of unfinished server-side multipart uploads.

`--manifest <path>` reads a user-provided UTF-8 selection list without deleting
it. Explorer uses a separate internal, validated app-owned temporary manifest
that is removed after reading. No recursive manifest cleanup is performed.

Credentials use the INI file until optional DPAPI migration. Treat it as a secret and do not
share it. Logs include local filenames, destination URLs, and error diagnostics.

## Build And Test

Run build.ps1 from development with PowerShell 7, MSVC x64 and the Windows SDK.
The script discovers Visual Studio with vswhere. Build output goes into the
development directory. Deploy the tested EXE and runtime folder alongside s5cmd.exe. The signing
key is temporary. Keep the signed package cache in .build to reuse its certificate.
A clean build generates a new certificate.

```powershell
.\build.ps1
.\build.ps1 -Test -OutputPath '.build\UploadToS3.candidate.exe'
```

The second command builds a candidate without replacing the installed executable
and runs offline tests. They use mock child processes, temporary local files,
hidden windows, an unrelated test COM class, and a private clipboard window
station. They never read real S3 credentials, contact the S3 endpoint, install
packages, restart Explorer, or change the user's clipboard. The clipboard group
explicitly reports a skip if an isolated window station cannot be created.

After building the tests, run `.\.build\UploadToS3Tests.exe --ui-smoke`
to inspect the live progress and failure views with sample data. Click Cancel
to show the failure details, then Retry Failed to verify the retry selection.
This does not contact S3 or change the clipboard.

The tests cover progress parsing, transfer/finalization timeouts, child-process
cancellation, bounded diagnostics, URL encoding, folders, duplicate keys,
manifest ownership, partial results, default/optional tuning, COM idle exit,
clipboard ownership/contention/retry, and control layout bounds. Real endpoint
uploads, Explorer activation, package installation/uninstallation, and visual
appearance on different display scales still need interactive integration tests.

The package regression test uses the installed SDK MakeAppx tool to create and
unpack an unsigned identity package containing no executable. It verifies the
external-location declaration and Explorer COM extensions without signing,
changing certificate trust, or registering the package.
