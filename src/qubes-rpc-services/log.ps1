# THE ONE DIRECTORY (docs/ADR-logging.md 1), for LogStart and for a writer that names its own file
# (Write-QwtLogLine -Module, the updater's DISM and relay paths). The rule lives in windows-utils' log.c.
# This file keeps only its first step - the registry LogDir when that directory exists, the path nearly
# every call takes, for the cost of a registry read - and ASKS the library for everything after it: the
# fall-through to Q:\Qubes Logs and then the system drive, and the line that says so. Owner 2026-11-27:
# ask only on fallback - the call costs ~90 ms in a fresh powershell.exe (measured on win11de-uc), and
# every PowerShell qrexec service loads this file. $global:QwtLogDirNote is that line, or ''.
# Never $null - a $null directory made "\name.log" a stray log at the root of the current drive.
function Get-QwtLogDir {
    $d = $null
    try { $d = [string](Get-ItemPropertyValue "hklm:\Software\Invisible Things Lab\Qubes Tools" LogDir -ErrorAction Stop) } catch { }
    if ($d -and [IO.Directory]::Exists($d)) { $global:QwtLogDirNote = ''; return $d }
    $r = QwtAskLogDir
    $global:QwtLogDirNote = [string]$r.Note
    return [string]$r.Dir
}

# ASK windows-utils.dll's LogGetDirectory, once per process. Reflection.Emit's DefinePInvokeMethod, not
# Add-Type: Add-Type compiles C# in the process, measured at ~280 ms against ~90 ms. PreserveSig, or the
# runtime reads the DWORD as an HRESULT and every answer is 0 (measured: LogGetLevel read 0 where Add-Type
# read 3). [NullString]::Value, because PowerShell passes $null to a string parameter as "".
function QwtAskLogDir {
    # Get-Variable, not a read: under the installer's Set-StrictMode 1.0 reading the unset cache throws.
    $cached = Get-Variable -Name QwtLogDirAsked -Scope Global -ValueOnly -ErrorAction SilentlyContinue
    if ($cached) { return $cached }
    $r = $null
    if (-not $env:SystemDrive) {
        # Non-Windows host: only the offline suites get here, and there is no library to ask.
        $t = [IO.Path]::GetTempPath()
        $r = @{ Dir = $t; Note = "LogDir cannot be used and windows-utils cannot be asked on this host - logging to '$t'" }
    } else {
        $why = $null
        try {
            $asm = [AppDomain]::CurrentDomain.DefineDynamicAssembly((New-Object Reflection.AssemblyName 'QwtLogNative'), 'Run')
            $tb = $asm.DefineDynamicModule('QwtLogNative').DefineType('QwtLogNative', 'Public,Class,Sealed,Abstract')
            $m = $tb.DefinePInvokeMethod('LogGetDirectory', 'windows-utils.dll', 'Public,Static,PinvokeImpl', 'Standard', [uint32],
                [Type[]]@([string], [Text.StringBuilder], [uint32], [Text.StringBuilder], [uint32]), 'Cdecl', 'Unicode')
            $m.SetImplementationFlags('PreserveSig')
            $native = $tb.CreateType()
            $dir = New-Object Text.StringBuilder 32768    # MAX_PATH_LONG
            $note = New-Object Text.StringBuilder 1024    # LOG_DIR_NOTE_MAX
            $rc = $native::LogGetDirectory([NullString]::Value, $dir, [uint32]32768, $note, [uint32]1024)
            if ($rc -eq 0) { $r = @{ Dir = $dir.ToString(); Note = $note.ToString() } }
            else { $why = "windows-utils found no usable log directory (error $rc): $($note.ToString())" }
        } catch {
            $why = "windows-utils LogGetDirectory could not be asked ($($_.Exception.Message))"
        }
        if (-not $r) {
            # THE LIBRARY COULD NOT ANSWER - windows-utils.dll missing, or older than LogGetDirectory. The
            # rule's last step, said as such in the line this writer puts first.
            $last = Join-Path $env:SystemDrive 'Qubes Logs'
            $r = @{ Dir = $last; Note = "$why - logging to '$last'" }
        }
    }
    $global:QwtLogDirAsked = $r
    return $r
}

function LogStart {
    # -ErrorAction Stop AND a catch. Without it the read is NON-TERMINATING under the default
    # $ErrorActionPreference='Continue', which is what the guest runs these under: $logDir became
    # $null, "$logDir\$logName" became the RELATIVE "\VMExec.ps1-20261008.log", and the line was
    # written to the ROOT OF THE CURRENT DRIVE - a new stray log outside the one common location,
    # which nothing collects. Measured 2026-10-08 (tools/tests/ps-log-sink-test.ps1).
    $logDir = Get-QwtLogDir
    # get the originating script path
    $basePath = (Get-PSCallStack | Where-Object { $_.ScriptName } | Select-Object -Last 1).ScriptName
    $baseName = Split-Path -Leaf -Path $basePath
    # ONE FILE PER SCRIPT PER DAY, not one per process. A per-pid name turned a few hundred qrexec
    # calls into a few hundred files, which starved the log sweep's file budget and made it skip the
    # death record the release gate exists to read. The DATE stays in the name because the retention
    # sweep deletes by age: a name with no date would keep its first creation time for ever.
    $logname = "$baseName-$(Get-Date -Format "yyyyMMdd").log"
    # [IO.Path]::Combine, not Join-Path: Join-Path throws DriveNotFound for a LogDir on a drive that does not
    # exist (Q: on a qube whose private volume is missing), which ends a caller running under ErrorAction
    # Stop. Combined, the write fails instead and says the line was LOST, as every other loss does.
    $global:qwtLogPath = [IO.Path]::Combine([string]$logDir, $logName)
    # AN UNREADABLE LogLevel MUST NOT SILENCE ANYTHING, LEAST OF ALL AN ERROR. This read had the
    # same missing -ErrorAction, so a failure left $qwtLogLevel unset - and `1 -le $null` is False
    # on PowerShell, measured. Every level, LogError included, returned without writing a line and
    # without a word on stderr: a guest whose LogLevel value was gone went completely dark and the
    # sweep read it as clean. The default is 3 (INFO), which is what the MSI ships.
    $lvl = $null
    try { $lvl = Get-ItemPropertyValue "hklm:\Software\Invisible Things Lab\Qubes Tools" LogLevel -ErrorAction Stop } catch { }
    $lvlBad = $false
    if ($null -eq $lvl -or -not ([int]::TryParse([string]$lvl, [ref]$null)) -or [int]$lvl -lt 1 -or [int]$lvl -gt 5) {
        $lvl = 3
        $lvlBad = $true
    }
    $global:qwtLogLevel = [int]$lvl
    # SAY IT, once, in the log itself as well as on stderr: a qrexec service's stderr goes back to
    # dom0, but a task-hosted one's is discarded, and a sink that moves or re-levels itself in
    # silence is the same defect as any other quiet fallback here.
    # The library's line, as log.c writes it: first in the file, naming every step that failed.
    if ($global:QwtLogDirNote) {
        $m = "QWTLOGDIRFALLBACK $global:QwtLogDirNote"
        try { [Console]::Error.WriteLine($m) } catch { }
        LogAppendLine "[$(Get-Date -Format 'yyyyMMdd.HHmmss.fff')-$PID-W] $m"
    }
    if ($lvlBad) {
        $m = "qwt log: LogLevel is unreadable or out of range - defaulting to 3 (INFO)"
        try { [Console]::Error.WriteLine($m) } catch { }
        LogAppendLine "[$(Get-Date -Format 'yyyyMMdd.HHmmss.fff')-$PID-W] $m"
    }
}

function Log {
    param (
        [ValidateRange(1,5)][int]$level,
        [string]$msg
    )

    if ($qwtLogPath -eq $null) {
        LogStart
    }

    if ($level -le $qwtLogLevel) {
        # THE PID IS PART OF THE PREFIX, not of the filename. tools/log-sweep.py's WINUTILS_RE
        # requires a pid between the timestamp and the level; without it every one of these logs
        # fell to the 'plain' family, where parse_plain records each line with ts=None - so the
        # lines could not be joined to a boot and no --since window could place them. An ERROR the
        # gate cannot timestamp is an error it cannot attribute. (The FILENAME keeps no pid: one
        # file per script per day. A per-pid name turned a few hundred qrexec calls into a few
        # hundred files and starved the sweep's file budget.)
        $null = Write-QwtLogLine ([string]"EWIDV"[$level-1]) $msg
    }
}

# ONE LINE, UNCONDITIONALLY, AND SAY WHETHER IT LANDED. The writers moved into the one directory
# (docs/ADR-logging.md, Decision 2026-11-01) wrote every line before the move, so this has NO level
# filter - VMExec.ps1's audit line bypasses the filter for the same reason (a guest configured below
# INFO must not lose lines whose write used to be unconditional). Log and LogError..LogVerbose keep
# the filter and call this.
# -Module names the file, `<Module>-<yyyyMMdd>.log`, dated the first time the module is used in this
# process (log.c's rule: named at start). A script that can run INSIDE another script's process -
# vmupdate-shim.ps1 inside VMExec.ps1 - would otherwise write into the caller's file, because
# LogStart names the file after the OUTERMOST script on the stack. Without -Module: LogStart's file.
# RETURNS [bool]: $true written, $false lost (the loss is already said on stderr). A caller must
# consume it ($ok = ... or $null = ...): an unconsumed $true goes to the output stream, which for a
# qrexec service is the reply dom0 reads.
# -Echo also writes the message to the console - stderr for E, stdout otherwise - for a qrexec handler
# whose caller shows the handler's stderr when it exits non-zero (qubes.ResizeDisk).
function Write-QwtLogLine {
    param(
        [Parameter(Mandatory, Position = 0)][ValidateSet('E', 'W', 'I', 'D', 'V')][string]$Level,
        [Parameter(Mandatory, Position = 1)][AllowEmptyString()][string]$Message,
        [string]$Module,
        [switch]$Echo
    )
    if ($Echo) { if ($Level -eq 'E') { [Console]::Error.WriteLine($Message) } else { [Console]::Out.WriteLine($Message) } }
    if ($Module) {
        # Get-Variable, not a read: the installer runs ensure-autologon.ps1 and quiet-desktop.ps1 IN ITS
        # PROCESS under Set-StrictMode 1.0, where reading the unset cache throws and ends the script.
        if (-not (Get-Variable -Name QwtLogPathByModule -Scope Script -ErrorAction SilentlyContinue)) { $script:QwtLogPathByModule = @{} }
        $path = $script:QwtLogPathByModule[$Module]
        if (-not $path) {
            $dir = Get-QwtLogDir
            # The writer creates the directory, as log.c does (CreateDirectory before its first line): a script of ours can
            # run before any windows-utils program has made it. A failure here is said by the write below (line LOST).
            if (-not (Test-Path -LiteralPath $dir)) { try { $null = New-Item -ItemType Directory -Path $dir -Force -ErrorAction Stop } catch { } }
            $path = [IO.Path]::Combine($dir, ("$Module-" + (Get-Date -Format 'yyyyMMdd') + '.log'))
            $script:QwtLogPathByModule[$Module] = $path
            if ($global:QwtLogDirNote) { $null = QwtAppendLine $path "[$(Get-Date -Format 'yyyyMMdd.HHmmss.fff')-$PID-W] QWTLOGDIRFALLBACK $global:QwtLogDirNote" }
        }
    } else {
        if ($null -eq $global:qwtLogPath) { LogStart }
        $path = $global:qwtLogPath
    }
    $line = "[$(Get-Date -Format 'yyyyMMdd.HHmmss.fff')-$PID-$Level] $Message"
    $ok = QwtAppendLine $path $line
    if ($Level -eq 'E') { QwtConsoleLine ([IO.Path]::GetFileNameWithoutExtension("$path") -replace '-\d{8}$', '') $line }
    return $ok
}

# EVERY ERROR LINE ALSO GOES TO dom0, as windows-utils log.c's LogToConsole does for our programs:
# xencons_monitor serves the qube's Xen PV console as a message pipe that only SYSTEM and Administrators
# can open, and dom0 logs the console outside the qube. One connect attempt, one write well under the
# pipe's 1024-byte buffer, close. It never throws and logs nothing itself; a copy that does not go
# through (no console yet, a user token) is counted and the next one that does says how many.
# Printable ASCII on one line: dom0 terminals render that file.
function QwtConsoleLine([string]$Module, [string]$Line) {
    if (-not (Get-Variable -Name QwtConsoleMissed -Scope Script -ErrorAction SilentlyContinue)) { $script:QwtConsoleMissed = 0 }
    $p = $null
    try {
        $p = New-Object System.IO.Pipes.NamedPipeClientStream('.', 'ProtectedPrefix\Administrators\xencons\default', [System.IO.Pipes.PipeDirection]::Out)
        $p.Connect(0)
        $text = ("QWT $Module $Line" -replace '[\r\n]+', ' ' -replace '[^\x20-\x7E]', '?')
        if ($text.Length -gt 400) { $text = $text.Substring(0, 400) }
        if ($script:QwtConsoleMissed -gt 0) { $text += " ($($script:QwtConsoleMissed) earlier error line(s) of this process not copied)" }
        $bytes = [Text.Encoding]::ASCII.GetBytes("`r`n$text`r`n")
        $p.Write($bytes, 0, $bytes.Length)
        $script:QwtConsoleMissed = 0
    } catch {
        $script:QwtConsoleMissed++
    } finally {
        if ($p) { try { $p.Dispose() } catch { } }
    }
}

function LogAppendLine {
    # Concurrent invocations of one script share one file. QwtAppendLine appends append-only, so
    # their lines interleave but never overwrite; an open that still fails (an IOException from a
    # holder that does not share) is RETRIED - briefly and a bounded number of times - and a line
    # that still cannot be written SAYS SO on stderr. A dropped log line is never silent.
    param([string]$line)
    $null = QwtAppendLine $global:qwtLogPath $line
}

# LogAppendLine's loop, with the path given and the outcome returned. LogAppendLine stays a statement
# that emits nothing, so no existing caller starts printing True into a qrexec reply.
# THE FILE IS OPENED THE WAY winutils/src/log.c OPENS IT: shared for read and write, written as UTF-8,
# a new file starting with log.c's BOM. Add-Content, used here until 2026-11-18, shares neither: measured
# on Windows PowerShell 5.1.26100 (Win11 26300), a reader opening the file as the log sweep does collided
# 180706 times while an Add-Content loop wrote, and the WRITER died at line 117 of 3000 because it cannot
# open a file a reader holds - each such line is LOST here after the 20 attempts below. A FileStream
# shared ReadWrite in the same probe: 0 collisions, 3001 of 3001 lines. Add-Content also wrote a new file
# in the ANSI code page (1252: a-umlaut as E4), which every reader of ours decodes as UTF-8.
function QwtAppendLine {
    param([string]$path, [string]$line)
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($line + "`r`n")
    # APPEND-ONLY, AS log.c OPENS IT: AppendData WITHOUT WriteData, so each write lands at the end of the
    # file whatever another process appended since this one opened it ("write operations will not
    # overwrite existing data if this flag is specified without FILE_WRITE_DATA", File Access Rights
    # Constants). FileAccess.Write, used from 9fd3b1f, carries WriteData: .NET seeks to the end ONCE at the
    # open and writes there, so two processes opening together wrote at ONE offset and the second line
    # overwrote the first's head - measured on build-4.3.45.1362, win11-reinstall, record-reboot-cause.ps1:
    # an 86-byte id=41 line over the first 86 bytes of a concurrent id=1074 line, sweep INVALID.
    # THE BOM BELONGS TO WHOEVER CREATES THE FILE (log.c's CREATE_NEW): a length check lets two first
    # writers both read zero and both write one. The line goes out in ONE Write, so it is one WriteFile.
    $rights = [System.Security.AccessControl.FileSystemRights]::AppendData
    for ($attempt = 1; $attempt -le 20; $attempt++) {
        try {
            # Write-through, as Install-QwtImproved.ps1 Write-MirrorLine: a line that reached the file must
            # survive the hang the log volume exists to record.
            $fs = $null
            $out = $bytes
            try {
                # ::new, not New-Object: New-Object hands the catch a MethodInvocationException whose
                # HResult is 0x80131501, so the file-exists test below never saw 80 and every writer but
                # the creator lost its line (measured on Windows PowerShell 5.1, win11r-shr, 2026-11-18).
                $fs = [System.IO.FileStream]::new($path, [System.IO.FileMode]::CreateNew, $rights, [System.IO.FileShare]::ReadWrite, 4096, [System.IO.FileOptions]::WriteThrough)
                $out = [byte[]](0xEF, 0xBB, 0xBF) + $bytes
            } catch [System.IO.IOException] {
                # ERROR_FILE_EXISTS (80): another writer created it and owns the BOM. Anything else -
                # a collision, a missing directory - goes to the handlers below.
                if (($_.Exception.HResult -band 0xFFFF) -ne 80) { throw }
            }
            if ($null -eq $fs) {
                $fs = [System.IO.FileStream]::new($path, [System.IO.FileMode]::Append, $rights, [System.IO.FileShare]::ReadWrite, 4096, [System.IO.FileOptions]::WriteThrough)
            }
            try { $fs.Write($out, 0, $out.Length) } finally { $fs.Dispose() }
            return $true
        } catch [System.IO.DirectoryNotFoundException] {
            # An IOException too, but not a collision: the directory is gone. Twenty retries would
            # only cost 300 ms per line of a pass that cannot log at all.
            [Console]::Error.WriteLine("qwt log: line LOST ($($_.Exception.Message)): $line")
            return $false
        } catch [System.IO.IOException] {
            Start-Sleep -Milliseconds 15
        } catch {
            # Not a collision - the path is wrong, the disk is full, access is denied. Retrying
            # that would only hide it.
            [Console]::Error.WriteLine("qwt log: line LOST ($($_.Exception.Message)): $line")
            return $false
        }
    }
    [Console]::Error.WriteLine("qwt log: line LOST after 20 contended attempts: $line")
    return $false
}

# The level filter of Log, for LogError..LogVerbose: they call Write-QwtLogLine directly, never Log,
# so a script that defines its own `Log` after dot-sourcing this file cannot capture them.
function QwtLogLevelAllows([int]$level) {
    if ($null -eq $global:qwtLogPath) { LogStart }
    return ($level -le $global:qwtLogLevel)
}

function LogError {
    param([string]$msg)
    if (QwtLogLevelAllows 1) { $null = Write-QwtLogLine E $msg }
}

function LogWarning {
    param([string]$msg)
    if (QwtLogLevelAllows 2) { $null = Write-QwtLogLine W $msg }
}

function LogInfo {
    param([string]$msg)
    if (QwtLogLevelAllows 3) { $null = Write-QwtLogLine I $msg }
}

function LogDebug {
    param([string]$msg)
    if (QwtLogLevelAllows 4) { $null = Write-QwtLogLine D $msg }
}

function LogVerbose {
    param([string]$msg)
    if (QwtLogLevelAllows 5) { $null = Write-QwtLogLine V $msg }
}
