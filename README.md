# UploadToS3

Upload files and folders to S3 from the **Windows 11 right-click menu**. The app
shows live progress, supports canceling and retrying, and copies successful
upload links. Ordinary transfers use a separate `s5cmd.exe`.

## Quick start

### 1. Put the files together

Use a permanent folder. This repository contains source code; build
`UploadToS3.exe` and `runtime/` using the [build instructions](#build-from-source).
Get the Windows executable from the [official s5cmd releases](https://github.com/peak/s5cmd/releases).

```text
UploadToS3/
  UploadToS3.exe
  s5cmd.exe
  runtime/
  s5cmdconfig.txt
  s5cmd-credentials.ini
```

### 2. Configure S3

Copy [`s5cmdconfig.txt.example`](s5cmdconfig.txt.example) to
`s5cmdconfig.txt` next to the executable and replace the example values:

```ini
endpoint_url=https://s3.example.com
bucket=my-upload-bucket
region=us-east-1
public_base_url=https://s3.example.com
prefix=uploads
overwrite=rename
```

- **`endpoint_url` and `bucket` are required.** Use the HTTPS S3 API endpoint
  and bucket name given by your provider.
- **`region`** must match your provider. If omitted, it defaults to `us-east-1`.
- **`public_base_url`** is the base URL for copied links; it defaults to the
  endpoint. Links contain the bucket and object key. Uploading and copying a
  URL do not grant public read access.
- **`prefix`** is an optional folder-like prefix for new objects.
- **`overwrite`** controls name collisions. The example uses `rename` to
  avoid replacing an existing object. The app default is `replace`; use
  `skip` if you want to leave existing objects alone. Both `rename` and
  `skip` require permission to check objects with HEAD.

Put your S3 credentials in a **local** `s5cmd-credentials.ini` using the
standard AWS `[default]` profile with `aws_access_key_id` and
`aws_secret_access_key`. Do not commit this file or your real configuration.
Optionally, `--setup-credentials` encrypts the default profile with Windows
DPAPI and replaces the plaintext INI after confirmation. Keep a separate
secure backup first.

### 3. Try one file, then install the menu

Run these commands from the app folder in PowerShell:

```powershell
.\UploadToS3.exe --diagnose
.\UploadToS3.exe "C:\path\to\small-test.txt"
.\UploadToS3.exe --install
```

Right-click a file, folder, or mixed selection in File Explorer and choose
**Upload to S3**. Folder uploads include files in subfolders and preserve the
selected folder name. If the menu does not appear, restart Explorer and try
again. Windows may request elevation to trust the package certificate.

Run `.\UploadToS3.exe --uninstall` before moving the folder or replacing the
build with one signed using a different certificate.

## During and after an upload

- **Cancel** stops the current batch. A canceled or timed-out transfer can
  still leave an object or incomplete multipart upload on the server.
- **Copy Links** copies successful URLs again without uploading again.
- **Retry Failed** retries unfinished files with their original keys and settings.
- **Open Log** opens the diagnostics. Logs and link history are under
  `%LOCALAPPDATA%\UploadToS3` and may include private paths and URLs.

## Optional settings

| Setting | Default | What it does |
| --- | --- | --- |
| `verify_after_upload` | `false` | Checks remote size with HEAD, not file contents. |
| `batch_small_files` | `true` | Allows parallel batches of small files in replace mode. |
| `resume_large_files` | `true` | Allows multipart resume for unchanged large files in replace mode. |
| `resume_threshold_mib` / `resume_part_mib` | `512` / `32` | Minimum file size for resume and size of each part. |
| `stall_timeout_seconds` / `finalize_timeout_seconds` | `120` / `600` | Limits for stalled transfer and server confirmation. |
| `s5cmd_concurrency` / `s5cmd_part_size` | Unset | Override s5cmd tuning only when needed. |

## Build from source

In the repo root, use PowerShell 7 with MSVC x64, the Windows SDK, the .NET
SDK, and the .NET Framework 4.8 targeting pack. The build restores NuGet
dependencies and creates the EXE, the signed Explorer identity package
embedded in it, and the `runtime/` folder. A clean build generates a new
package certificate.

```powershell
.\build.ps1
.\build.ps1 -Test -OutputPath '.build\UploadToS3.candidate.exe'
```

The test command runs offline. To check the actual window with sample data,
run `.\.build\UploadToS3Tests.exe --ui-smoke`, then click **Cancel** and
**Retry Failed**. Neither check uploads anything to S3.
