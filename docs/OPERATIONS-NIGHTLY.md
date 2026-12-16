<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Nightly Hardware Gates Operations Runbook

This runbook documents the owner-managed nightly WHPX + GPU hardware gate job (`tools/run_hw_nightly.ps1`) introduced in Phase 7A.5 Story `S5.2` (Decision `D7`).

## 1. Security & Architecture Model (Decision D7)

GitHub-hosted runners do not provide WHPX or a hardware GPU, and a self-hosted GitHub Actions runner attached to a public repository can be handed untrusted pull-request code. QivPlayer therefore uses a strictly **outbound-only** architecture:

- **Dedicated clone:** The task runs inside its own clean Git clone, never the active development checkout.
- **Script outside the clone:** The scheduled copy of `run_hw_nightly.ps1` lives **outside** the clone (for example `C:\QivNightly\run_hw_nightly.ps1`) so a `git checkout` cannot replace the script that is running. The script refuses to run if its own path is inside `-Clone`.
- **Main branch only:** The script runs `git fetch origin main` and checks out `origin/main` detached. Nothing on the workstation accepts inbound work from GitHub or executes pull request code.
- **Host & user safety:**
  - Never stops a running `qivplayer.exe` and never touches `%LOCALAPPDATA%\QivPlayer\instances\*` or the staged `userdata.ext4.img`.
  - If any `qivplayer.exe` process is running, it posts `state=error` (`skipped: a QivPlayer instance was running`) and exits immediately.
  - Compares the staged image's `IMAGE_MANIFEST.json` `repo_commit` against `origin/main` over `common/` and `guest/` (excluding host-side fuzz corpus/golden/Linux CI files) and skips with `skipped: the staged image is older than the guest code` if guest code changed since the image was staged.
  - Uses `SetThreadExecutionState` to prevent Windows S3 sleep during the run and restores the previous state in `finally`.
- **Privacy:** Full console logs and Catch2 JUnit XML files stay local under `%LOCALAPPDATA%\QivPlayerNightly\logs`. The public GitHub commit status (`hw-gates/nightly`) is a single sanitized line (`<= 140` characters) containing no local paths, user names, or test output.

## 2. One-Time Workstation Setup (Owner Steps)

Run the following commands in **Windows PowerShell 5.1 (`powershell.exe`)** under your normal user account:

### Step 1: Create the dedicated nightly clone and copy the script outside it

If your staged ANGLE DLLs and AOSP image live under `J:\DevDrive\qiv-deps\`, placing the nightly clone at `J:\DevDrive\QivPlayer-nightly` allows `tools/build.ps1` to auto-detect `..\qiv-deps\stage\angle\bin` without extra environment variables:

```powershell
# 1. Create a dedicated clone separate from J:\DevDrive\QivPlayer
git clone https://github.com/redwan-cse/QivPlayer.git J:\DevDrive\QivPlayer-nightly

# 2. Copy run_hw_nightly.ps1 outside the clone
New-Item -ItemType Directory -Force -Path C:\QivNightly | Out-Null
Copy-Item -LiteralPath J:\DevDrive\QivPlayer-nightly\tools\run_hw_nightly.ps1 `
          -Destination C:\QivNightly\run_hw_nightly.ps1 -Force

# 3. Stage the built guest kernel & initramfs into the nightly clone's build\guest\ folder
#    (repeat whenever you rebuild the Linux 6.1 kernel or initramfs)
New-Item -ItemType Directory -Force -Path J:\DevDrive\QivPlayer-nightly\build\guest | Out-Null
Copy-Item -LiteralPath J:\DevDrive\QivPlayer\build\guest\* `
          -Destination J:\DevDrive\QivPlayer-nightly\build\guest\ -Force
```

*(If you place the clone outside `J:\DevDrive\`, such as `C:\QivNightly\QivPlayer`, also set user environment variables `QIV_ANGLE_STAGE_BIN=J:\DevDrive\qiv-deps\stage\angle\bin` and `QIV_PREV_AOSP_STAGE_DIR=J:\DevDrive\qiv-deps\stage\pre-w1-6i-f24d2d8`.)*

### Step 2: Create a minimal fine-grained GitHub Personal Access Token (PAT)

1. Open GitHub -> **Settings** -> **Developer settings** -> **Personal access tokens** -> **Fine-grained tokens** -> **Generate new token**.
2. Set **Token name** to `qivplayer-hw-nightly-status` and choose a bounded expiration (e.g., 90 days).
3. Under **Repository access**, select **Only select repositories** -> `redwan-cse/QivPlayer`.
4. Under **Repository permissions**, grant **only**:
   - **Commit statuses:** `Read and write`
   - Leave every other repository and account permission set to **No access**.
5. Authenticate `gh` with this token (or configure a dedicated `GH_TOKEN` scoped to the scheduled task; never commit or log the token):

```powershell
# Verify gh can reach the repository (never print the token)
gh auth status
```

### Step 3: Verify with a dry run (`-NoPost`)

Close any running `qivplayer.exe` instance, then run:

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\QivNightly\run_hw_nightly.ps1 `
    -Clone J:\DevDrive\QivPlayer-nightly `
    -ImageManifest J:\DevDrive\qiv-deps\stage\aosp16\IMAGE_MANIFEST.json `
    -NoPost
```

Expected output: builds `clang-cl-relwithdebinfo` with `-WarningsAsErrors`, runs all 49 D16 non-soak `[hw]` filters, writes logs and JUnit XMLs to `%LOCALAPPDATA%\QivPlayerNightly\logs`, prints `would post: success on <40-hex-sha> : 49 hardware gate filters passed`, and posts nothing to GitHub.

### Step 4: Register the daily Windows Scheduled Task

Run while logged in as your interactive desktop user (required because WHPX + D3D11/ANGLE/Vulkan tests open a GPU window in the active desktop session):

```powershell
$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument (
    '-NoProfile -ExecutionPolicy Bypass -File C:\QivNightly\run_hw_nightly.ps1 ' +
    '-Clone J:\DevDrive\QivPlayer-nightly ' +
    '-ImageManifest J:\DevDrive\qiv-deps\stage\aosp16\IMAGE_MANIFEST.json'
)
$trigger = New-ScheduledTaskTrigger -Daily -At 3:00AM
$principal = New-ScheduledTaskPrincipal -UserId $env:USERNAME -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -StartWhenAvailable
Register-ScheduledTask -TaskName 'QivPlayer nightly hardware gates' `
    -Action $action -Trigger $trigger -Principal $principal -Settings $settings
```

### Step 5: Confirm the first live status on `main`

Trigger one manual run (or wait until `03:00`) and verify the commit status on GitHub:

```powershell
Start-ScheduledTask -TaskName 'QivPlayer nightly hardware gates'
# After completion (~45-55 min):
gh api repos/redwan-cse/QivPlayer/commits/main/statuses --jq '.[0] | {context, state, description, created_at}'
```

## 3. Reading a Red Night

Inspect the latest log and per-filter JUnit XML files in `%LOCALAPPDATA%\QivPlayerNightly\logs\`:

```powershell
$latest = Get-ChildItem "$env:LOCALAPPDATA\QivPlayerNightly\logs\nightly-*.log" |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
Select-String -LiteralPath $latest.FullName -Pattern 'GATE_SUMMARY|SKIPPED|BUILD_EXCEPTION|HEAD='
```

Status meanings for `hw-gates/nightly`:

| State | Description | Meaning & Action |
|---|---|---|
| `success` | `49 hardware gate filters passed` | Full D16 non-soak suite passed on `main` with `0` failures and `0` unallowed skips. |
| `error` | `skipped: a QivPlayer instance was running` | An owner `qivplayer.exe` was open at 03:00; nightly runner did not disturb it. |
| `error` | `skipped: the staged image is older than the guest code` | A commit under `common/` or `guest/` landed on `main` after `IMAGE_MANIFEST.json`'s `repo_commit`. Rebuild and promote the staged image before the next run. |
| `failure` | `build failed` | `clang-cl-relwithdebinfo -WarningsAsErrors` failed; inspect the `nightly-*.log` build section. |
| `failure` | `failed (N/49): [filter1] ...` | One or more filters failed or skipped unexpectedly; open the matching `nightly-<stamp>-<slug>.xml` and log section. |
| `error` | `nightly script error: see the local log` | Git fetch, clean-tree check, or manifest read failed; inspect the tail of `nightly-*.log`. |

## 4. Updating the Scheduled Script Copy

Because `C:\QivNightly\run_hw_nightly.ps1` lives intentionally outside the clone, updates to `tools/run_hw_nightly.ps1` on `main` do not take effect automatically. After reviewing any change to `tools/run_hw_nightly.ps1` on `main`, copy it manually:

```powershell
Copy-Item -LiteralPath J:\DevDrive\QivPlayer-nightly\tools\run_hw_nightly.ps1 `
          -Destination C:\QivNightly\run_hw_nightly.ps1 -Force
```

## 5. Pausing or Turning It Off

To pause temporarily without deleting the task:

```powershell
Disable-ScheduledTask -TaskName 'QivPlayer nightly hardware gates'
# Re-enable later:
Enable-ScheduledTask -TaskName 'QivPlayer nightly hardware gates'
```

To remove completely:

```powershell
Unregister-ScheduledTask -TaskName 'QivPlayer nightly hardware gates' -Confirm:$false
Remove-Item -LiteralPath C:\QivNightly\run_hw_nightly.ps1 -Force
```

Then revoke the `qivplayer-hw-nightly-status` fine-grained PAT in GitHub **Settings -> Developer settings -> Personal access tokens**.
