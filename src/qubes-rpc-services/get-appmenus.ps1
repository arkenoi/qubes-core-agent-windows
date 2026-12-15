<#
 * The Qubes OS Project, http://www.qubes-os.org
 *
 * Copyright (c) Invisible Things Lab
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 #>

# THIS SERVICE MUST NOT FAIL. dom0 (qubesappmenus/receive.py) treats a non-zero exit as fatal:
#   if p.returncode != 0: raise QubesException("Error getting application list")
# and qvm-sync-appmenus then exits 1 with no application list at all - the failure a user sees as
# "Refresh applications ... returned non-zero exit status 1". A single throwing statement anywhere
# in here - an absent Start Menu folder, a shortcut that cannot be read, a registry write denied -
# used to take the whole sync down with it. Every stage is now guarded and the script always exits
# 0: reporting FEWER apps is a bad day, reporting NONE is a broken qube.
#
# Two more constraints from that same parser, both silent when violated:
#   * it decodes each line as ASCII and DROPS lines that are not - so a shortcut named in Cyrillic
#     or with a curly apostrophe loses its Name line and the entry is discarded with a warning;
#   * it reads at most 1024 bytes per line.
# Emit-Entry enforces both.
$ErrorActionPreference = 'Continue'

# log.ps1 sits next to this script. Do not depend on %QUBES_TOOLS% being set in the service
# environment: if it is not, dot-sourcing "\qubes-rpc-services\log.ps1" throws and the sync dies
# before it has read a single shortcut.
$logPs1 = Join-Path $PSScriptRoot 'log.ps1'
if (-not (Test-Path -LiteralPath $logPs1) -and $env:QUBES_TOOLS) {
    $logPs1 = Join-Path $env:QUBES_TOOLS 'qubes-rpc-services\log.ps1'
}
if (Test-Path -LiteralPath $logPs1) {
    try { . $logPs1 } catch { }
}
if (-not (Get-Command LogDebug -ErrorAction SilentlyContinue)) {
    function LogDebug($m) { }
    function LogInfo($m) { }
    function LogWarning($m) { }
    function LogError($m) { }
}

# Registry location for path hash -> full path mapping for GetImageRGBA
$RegistryMapPath = 'HKCU:\Software\Invisible Things Lab\Qubes Tools'
$RegistryMapKey = 'AppMap'
# HKLM MIRROR, because this script runs in a DIFFERENT QUBE from the one that reads the map.
#
# dom0 builds a template-based qube's application list from its TEMPLATE, so this script runs there
# and writes HKCU - while qubes.StartApp runs in the APPVM and resolves against the appvm's own
# HKCU. The user profile is on the PER-QUBE PRIVATE volume (measured: Q:\Users\...), so a template
# sync can never reach an appvm's HKCU. Measured cost, win11-app 2026-10-11: the owner clicked
# Calculator, the qube started, and the handler reported no AppMap entry (APPMAPWRONGHIVE).
# HKLM lives in C:\Windows\System32\config on the ROOT volume, which an appvm DOES take from its
# template, so a mirror there is inherited (Jev: premise 0.92, this fix 0.69 over the alternatives).
#
# WRITE ONLY, NO ACL CHANGES. The default HKLM\Software ACL is admin-write/user-read and is left
# exactly as it is; if this sync is not elevated the mirror simply does not happen and says so ONCE.
# HKCU stays the primary and is read first, so a qube that has been synced itself is unaffected.
$RegistryMapPathMachine = 'HKLM:\Software\Invisible Things Lab\Qubes Tools'
$script:MachineMapOk = $false

try { New-Item -Path $RegistryMapPath -Name $RegistryMapKey -Force -ErrorAction Stop | Out-Null }
catch { LogWarning "could not create the AppMap key: $($_.Exception.Message)" }

# NOT -Force ON THE MACHINE KEY. For a registry key -Force RECREATES it, which DELETES the values
# already there - and in an appvm those values ARE the template's inherited map. An appvm that ran
# its own sync would have wiped the baseline it inherited and then repopulated it from its own view;
# if that sync then failed partway, the qube would be left with less than it started with. HKLM is
# copy-on-write per qube, so an appvm's write never reaches another qube - the only damage -Force
# could do was to the qube doing the writing, which is exactly the one being helped. So: create the
# key only when it is absent, and let the per-name writes below add or update individual entries.
# The cost is that an app REMOVED since the last sync lingers in the mirror; it then fails at launch
# with a real error from Start-Process instead of resolving, which is the acceptable direction.
try {
    if (-not (Test-Path "$RegistryMapPathMachine\$RegistryMapKey")) {
        New-Item -Path $RegistryMapPathMachine -Name $RegistryMapKey -Force -ErrorAction Stop | Out-Null
    }
    $script:MachineMapOk = $true
}
catch { LogWarning "no HKLM AppMap mirror: $($_.Exception.Message). A TEMPLATE sync will not reach this template's appvms; each appvm needs its own sync." }

try { $WshShell = New-Object -ComObject 'WScript.Shell' -ErrorAction Stop }
catch { $WshShell = $null; LogWarning "WScript.Shell unavailable: $($_.Exception.Message)" }

$Sha1 = [System.Security.Cryptography.SHA1]::Create()
Function GetHash($string)
{
    $hash = [BitConverter]::ToString($Sha1.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($string))).Replace("-", "")
    return $hash.ToLowerInvariant()
}

$script:EmittedIds = @{}
$script:EmittedNames = @{}
$script:RecommendedIds = @()

# ------------------------------------------- which entries a fresh qube should have ENABLED
#
# NOT which are reported. Everything found is reported, always - see the note in Sweep. This decides
# only the RECOMMENDED DEFAULT SELECTION this script writes to its log, which dom0's `qwt-ng` sets as
# `menu-items` (and a template's `default-menu-items`). Availability is untouched.
#
# THE DEFAULT IS SHORT, AS ON LINUX. Owner 2026-12-15: «we do not need this huge list as DEFAULT apps,
# they need to be available for selection. it should be similar to linux: browser, file manager,
# terminal (maybe 4 of them: elevated or not, cmd or powershell), notepad. Office programs if they
# are in the qube.» An entry is in the default when the PROGRAM it starts is one of those, with no
# arguments - the program's file name, never a displayed or folder name, so it holds on a localized
# Windows. 64-bit PowerShell only: the SysWOW64 copy is the same terminal twice. Built-ins that
# duplicate one (Run Terminal, Open File Manager), Store apps and everything else stay available.
$script:DefaultAppExes = @(
    'msedge.exe', 'firefox.exe', 'chrome.exe'                         # browser
    'cmd.exe', 'powershell.exe'                                       # terminals
    'notepad.exe'
    'winword.exe', 'excel.exe', 'powerpnt.exe', 'outlook.exe', 'onenote.exe',
    'msaccess.exe', 'mspub.exe', 'visio.exe', 'winproj.exe'           # Office
)
# Built-ins carry no shortcut to read; these are the ones in the default (the elevated terminals have
# no shortcut at all; the rest appear only where the guest has no shortcut of its own). The file
# manager is Qubes' own fixed `qubes-open-file-manager`, always emitted: Windows 11's File Explorer
# shortcut does not name explorer.exe (measured 2026-12-15, the sc template's default came out
# without one), and explorer.exe is not matched by program either, or a Windows 10 shortcut that
# does name it would list the file manager twice.
$script:DefaultBuiltinIds = @('edge', 'qubes-open-file-manager', 'cmd', 'cmd-admin', 'powershell', 'powershell-admin', 'notepad')
# Store apps in the default, by AppUserModelID. Windows 11's Notepad is one, and where it is installed the built-in
# Notepad yields to it by name (measured 2026-12-15 on a retail clone: the default came out without Notepad).
$script:DefaultStoreAppIds = @('Microsoft.WindowsNotepad_8wekyb3d8bbwe!App')

# HISTORY OF THE FIRST DEFAULT (2026-10-07), kept for the measurement. On win11de-qwt (German 25H2, 26200.8037) 2026-10-07: the sweep below reported 38
# entries and TWENTY of them - more than half the menu - came from one Start Menu folder,
# "Administrative Tools": Component Services, Computer Management, dfrgui, Disk Cleanup, Event
# Viewer, iSCSI Initiator, Memory Diagnostics Tool, ODBC Data Sources (32-bit), ODBC Data Sources
# (64-bit), Performance Monitor, Print Management, RecoveryDrive, Registry Editor, Resource
# Monitor, Security Configuration Management, services, System Configuration, System Information,
# Task Scheduler, Windows Defender Firewall with Advanced Security.
#
# That is what a FRESHLY CREATED qube shows, because dom0 enables everything available until
# somebody makes a selection, and it never takes that selection from the guest. So the first thing
# a user saw in a new Windows qube's menu was twenty MMC snap-ins with the real applications buried
# among them.
#
# THE FIX IS THE DEFAULT SELECTION, NOT THE REPORT. An earlier version of this file dropped these
# twenty from the report, which also dropped them from dom0's AVAILABLE list, which meant nobody
# could ever tick them in Settings -> Applications again. The owner rejected that, correctly: "you
# silently dropped most of the apps and tell me that it is fine?" Availability is the user's choice
# and this service does not get to make it. All of them are reported. That first default left only
# the Administrative Tools folder out - 27 of 46 entries on a fresh sc template - which the owner
# found far too long (above).

# Pure. Exactly what Emit-Entry will put on the wire for a value. dom0 decodes each line as ASCII
# and DROPS the line if it is not, and reads at most 1024 bytes of it - see the header.
Function Get-QwtSafeValue($value)
{
    $safe = ("$value" -replace '[^\x20-\x7E]', '')
    if ($safe.Length -gt 400) { $safe = $safe.Substring(0, 400) }
    return $safe
}

# Pure. The key an id is remembered under, so an id inserted by one path and looked up by another
# is the SAME key. The two sides disagreed: scanned entries inserted a sanitised, lower-cased id
# while the built-in check looked its own up raw - it only ever worked because every built-in id
# happens to be lower-case already.
Function Get-QwtIdKey($id)
{
    return (("$id" -replace '[^a-zA-Z0-9._-]', '_')).ToLowerInvariant()
}

# Pure. The desktop-entry NAME dom0 will end up with - what Emit-Entry prints before the colon, and
# therefore the only string `menu-items` can be matched against (receive.py keys the whitelist on
# os.path.basename). Shared with Emit-Entry rather than re-derived: the recommendation below was
# built from the RAW id and so named "Windows_PowerShell-Windows_PowerShell_ISE_(x86).desktop",
# while the line actually emitted reads "..._ISE__x86_.desktop". `menu-items` ignores a name it
# cannot match, silently, so an admin pasting that value would have lost that one entry from the
# menu with nothing to indicate why. Measured on the guest 2026-10-07.
Function Get-QwtDesktopName($id)
{
    $safe = ("$id" -replace '[^a-zA-Z0-9._-]', '_')
    if ($safe -notlike '*.desktop') { $safe = "$safe.desktop" }
    return $safe
}

# Pure. THE KEY THE APPMAP MUST BE WRITTEN UNDER, which is the id dom0 will hand back to
# qubes.StartApp - the emitted desktop name without its .desktop suffix, NOT the raw id.
# Emit-Entry sanitises an id ([^a-zA-Z0-9._-] -> '_') before printing it, while the AppMap was
# written from the raw string, so the two disagreed for any name carrying a character outside that
# class. A real example from the measured guest: "Windows PowerShell (x86).lnk" is reported to dom0
# as `Windows_PowerShell__x86_` and was stored under `Windows_PowerShell_(x86)`, so launching it
# answered "no AppMap entry" - the same silent dead menu entry this file already documents for the
# RECOMMENDATION list (measured 2026-10-07). One derivation, used by every writer.
Function Get-QwtAppMapKey($id)
{
    return ((Get-QwtDesktopName $id) -replace '\.desktop$', '')
}

# Pure. The key a DISPLAYED name is remembered under: what dom0 will actually receive, lower-cased.
# Going through Get-QwtSafeValue is the point, not tidiness - two names are the same menu label iff
# their keys match. Keying on the RAW name let two shortcuts emit one identical label while the
# collision check saw two different strings, because the umlaut it compared on never reaches dom0:
# "Zubehor" with an o-umlaut arrives as "Zubehr". On a German guest that is the norm, not an edge.
Function Get-QwtNameKey($name)
{
    return (Get-QwtSafeValue $name).ToLowerInvariant()
}

# Pure. The path of a shortcut RELATIVE to the Start Menu root it was found under.
Function Get-QwtMenuRelativePath($fullPath, $basePath)
{
    $b = "$basePath".TrimEnd('\', '/')
    if ($b.Length -gt 0 -and $fullPath.Length -gt ($b.Length + 1) -and
        $fullPath.Substring(0, $b.Length) -eq $b) {
        return $fullPath.Substring($b.Length + 1)
    }
    return [System.IO.Path]::GetFileName($fullPath)
}

# Pure. Is a shortcut that starts $target with $arguments in the default set? By the program's file
# name, with no arguments (Run, Control Panel and folder shortcuts start explorer or control WITH one).
Function Test-QwtDefaultApp($target, $arguments)
{
    if (-not $target -or "$arguments".Trim()) { return $false }
    $t = [Environment]::ExpandEnvironmentVariables("$target")
    if ($t -match '\\SysWOW64\\') { return $false }
    return ($script:DefaultAppExes -contains ([System.IO.Path]::GetFileName($t).ToLowerInvariant()))
}

# Pure. The label the user sees. The folder prefix belongs in the desktop-entry ID, where it makes
# the id unique - putting it in the NAME is what produced, in the same measurement,
# "Windows PowerShell Windows PowerShell ISE", "Accessories-System Tools Character Map" and
# "Administrative Tools dfrgui". Use the shortcut's own name, and fall back to the prefixed form
# only when a different shortcut already took it, so two entries are never labelled identically.
Function Get-QwtMenuName($relativePath, $baseName, $takenNames)
{
    $candidates = @("$baseName")
    $parts = @("$relativePath" -split '[\\/]')
    if ($parts.Count -gt 1) {
        $dir = ($parts[0..($parts.Count - 2)] -join '-')
        if ($dir) { $candidates += "$dir $baseName" }
    }
    if (-not $takenNames) { return $candidates[0] }
    foreach ($c in $candidates) {
        if (-not $takenNames.ContainsKey((Get-QwtNameKey $c))) { return $c }
    }
    # Every form is taken, which has a real cause and not only a contrived one: two shortcuts whose
    # names differ ONLY in characters dom0 never receives are one single label by the time they
    # arrive - "Zubehor" with an o-umlaut and "Zubehr" both reach the menu as "Zubehr", and a
    # shortcut at the Programs root has no folder to fall back on either. Number it rather than
    # emit a second entry the user cannot tell apart. Bounded, because this service must not hang.
    $last = $candidates[$candidates.Count - 1]
    for ($n = 2; $n -le 99; $n++) {
        $c = "$last ($n)"
        if (-not $takenNames.ContainsKey((Get-QwtNameKey $c))) { return $c }
    }
    return $last
}

# Pure. Would reporting this built-in duplicate something the Start Menu sweep already reported?
# ID *or* the name the user would see - the id-only test let "Microsoft Edge" into the menu TWICE
# in the 2026-10-07 measurement: "Programs\Microsoft Edge.lnk" is id Microsoft_Edge and the
# built-in is id edge, so the ids never collided, while both lines read Name=Microsoft Edge and
# the entries were indistinguishable in dom0's menu.
Function Test-QwtBuiltinRedundant($id, $name, $emittedIds, $emittedNames)
{
    if ($emittedIds -and $emittedIds.ContainsKey((Get-QwtIdKey $id))) { return 'id' }
    if ($emittedNames -and $emittedNames.ContainsKey((Get-QwtNameKey $name))) { return 'name' }
    return ''
}

# One output line, ASCII-only and length-capped, because dom0 silently discards anything else.
Function Emit-Entry($id, $key, $value)
{
    # Stock emits "<name>.desktop:Key=Value" and dom0's parser makes the suffix optional, so both
    # shapes work - but the whole point of this fork is that its output is indistinguishable from
    # stock except where we mean it. Keep the suffix.
    $safeId = Get-QwtDesktopName $id
    Write-Host "$($safeId):$key=$(Get-QwtSafeValue $value)"
}

Function Set-AppMap($name, $value)
{
    try { New-ItemProperty -Path "$RegistryMapPath\$RegistryMapKey" -Name $name -PropertyType String -Value $value -Force -ErrorAction Stop | Out-Null }
    catch { LogWarning "AppMap write failed for '$name': $($_.Exception.Message)" }
    # the mirror is best-effort and silent per entry: one failure line per 93 entries is noise, and
    # the single reason was already reported where the key was created.
    if ($script:MachineMapOk) {
        try { New-ItemProperty -Path "$RegistryMapPathMachine\$RegistryMapKey" -Name $name -PropertyType String -Value $value -Force -ErrorAction Stop | Out-Null }
        catch { $script:MachineMapOk = $false; LogWarning "HKLM AppMap mirror stopped at '$name': $($_.Exception.Message)" }
    }
}

# Extract data from one shortcut file
Function ProcessLink($pathObj, $basepath)
{
    try {
        $relativePath = Get-QwtMenuRelativePath $pathObj.FullName $basepath
        $desktopFileName = $relativePath.Replace(' ', '_').Replace('\','-')
        $linkBaseName = $desktopFileName.Replace('.lnk', '.desktop') # fixme: check if it's at the end of the string

        $description = ''; $lnkTarget = ''; $lnkArgs = ''
        if ($WshShell) {
            try { $lnk = $WshShell.CreateShortcut($pathObj.FullName); $description = $lnk.Description; $lnkTarget = $lnk.TargetPath; $lnkArgs = $lnk.Arguments } catch { }
        }
        $targetPath = "cmd.exe /c `"$($pathObj.FullName)`""
        # We send .LNK file hash as icon name since the name can't contain some characters that can be in a file path
        # and the GetImageRGBA Qubes service needs to retrieve bitmap from this name alone.
        $targetHash = GetHash($pathObj.FullName)

        # Store the hash-LNK mapping in the registry for easy retrieval by GetImageRGBA.
        Set-AppMap $targetHash $pathObj.FullName
        # Store also basename-LNK location for qubes.StartApp service
        Set-AppMap (Get-QwtAppMapKey ($desktopFileName.Replace('.lnk', ''))) $pathObj.FullName

        LogDebug "$targetHash -> $targetPath"

        $id = $linkBaseName.Replace('.desktop','')
        $menuName = Get-QwtMenuName $relativePath $pathObj.BaseName $script:EmittedNames
        Emit-Entry $id 'Name' $menuName
        Emit-Entry $id 'Exec' $targetPath.Replace('\','\\')
        Emit-Entry $id 'Comment' $description
        Emit-Entry $id 'Icon' $targetHash
        $script:EmittedIds[(Get-QwtIdKey $id)] = $true
        $script:EmittedNames[(Get-QwtNameKey $menuName)] = $true
        # reported either way; only the RECOMMENDATION is the short default set
        if (Test-QwtDefaultApp $lnkTarget $lnkArgs) { $script:RecommendedIds += (Get-QwtDesktopName $id) }
    } catch {
        # One unreadable shortcut must not cost the user every other application.
        LogWarning "skipping shortcut '$($pathObj.FullName)': $($_.Exception.Message)"
    }
}

# todo: check if there are duplicated entries

Function Sweep($folderName)
{
    if (-not $WshShell) { return }
    try {
        $p = $WshShell.SpecialFolders.item($folderName)
        if (-not $p -or -not (Test-Path -LiteralPath $p)) {
            LogWarning "start menu folder '$folderName' not present - skipping"
            return
        }
        # EVERY shortcut is reported. What this service prints becomes dom0's AVAILABLE list
        # (qubesappmenus get_available_filenames: one .desktop template per entry reported), and
        # both selection paths are list comprehensions OVER that list - `menu-items` and
        # whitelisted-appmenus.list can only ever NARROW it, never add to it. So an entry we do not
        # report is one nobody can ever tick in Settings -> Applications.
        #
        # This loop briefly EXCLUDED the Administrative Tools folder - 20 of the 28 shortcuts on the
        # measured guest - to make a fresh qube's menu usable. That was the wrong fix and the owner
        # rejected it: "you silently dropped most of the apps and tell me that it is fine?" The
        # problem was never which apps are AVAILABLE, it was which are ENABLED BY DEFAULT, and the
        # lever for that is dom0's `menu-items` / `default-menu-items` - a stated prerequisite,
        # exactly like `vmexec` and `qrexec_timeout` already are. See docs/QVM-FEATURES.md.
        $shortcuts = @(Get-ChildItem -Path $p -Filter '*.lnk' -Recurse -ErrorAction SilentlyContinue)
        foreach ($s in $shortcuts) { ProcessLink $s $p }
    } catch {
        LogWarning "sweep of '$folderName' failed: $($_.Exception.Message)"
    }
}

# STORE / UWP APPS, which the .lnk sweep above cannot see at all.
#
# A modern Windows app has NO shortcut anywhere: it exists only in AppsFolder, addressed by its
# AUMID (PackageFamilyName!AppId). The sweep above reads *.lnk and nothing else, so Calculator,
# Photos, Terminal, Clock, the Store and the rest were never reported, never appeared in dom0's
# application list, and `qubes.StartApp+calculator` answered "not a built-in and has no AppMap
# entry" - correctly, because there was none.
#
# MEASURED on win11-app, 2026-10-11: the guest's Start Menu holds 41 shortcuts - 28 under
# ProgramData (Edge, Remote Desktop, Steps Recorder, Character Map, Component Services, Computer
# Management, Disk Cleanup, Event Viewer, iSCSI Initiator, ...) and 13 under the user profile
# (File Explorer, OneDrive, Magnify, Narrator, Command Prompt, Control Panel, Run, PowerShell,
# ...). Every one a legacy or admin tool; not one modern app. Meanwhile Calculator is installed
# and runnable. The owner, having tried it from the app menu: "there is no calculator entry in
# start menu, to begin with".
#
# Get-StartApps is the right primitive because it returns what the Start Menu ACTUALLY SHOWS -
# Name + AppID - for both kinds of entry. An AUMID always contains '!', which no file path does,
# so that is the discriminator; .lnk-backed rows are skipped here because the sweep above already
# reported them, with their icons.
#
# EVERY app is reported, deliberately. This file already carries the incident that settles it: the
# Administrative Tools folder was once excluded to make a fresh qube's menu tidier and the owner
# rejected it outright - "you silently dropped most of the apps and tell me that it is fine?".
# What is AVAILABLE is not the place to make a menu usable; dom0's menu-items is.
Function SweepStoreApps()
{
    # BOTH SOURCES, MERGED - not one with the other as a fallback.
    #
    # Get-StartApps returns what the START MENU shows. The owner's objection is the reason this is
    # not enough on its own: "but there is no calculator" - if an installed app is not listed in
    # the Start Menu, it is not in Get-StartApps either, and a fallback that only runs when that
    # cmdlet returns NOTHING would never fire for a PARTIAL list. The app would stay invisible for
    # exactly the reason this whole change exists.
    #
    # Get-AppxPackage lists what is INSTALLED FOR THIS USER regardless of the Start Menu, and on
    # the measured guest Calculator is there (STATUS Ok, USER user state=Installed) while absent
    # from every Start Menu folder. So both are enumerated and merged, keyed on the AUMID, which is
    # unique per app. Frameworks and resource packages carry no Applications entry in their
    # manifest and so contribute nothing.
    $apps = @()
    $seenAumid = @{}
    $script:QwtHiddenApps = 0
    try {
        foreach ($a in @(Get-StartApps -ErrorAction Stop)) {
            if ($a.AppID -and ($a.AppID -match '!') -and -not $seenAumid.ContainsKey($a.AppID)) {
                $seenAumid[$a.AppID] = $true
                $apps += $a
            }
        }
    } catch { LogWarning "Get-StartApps unavailable ($($_.Exception.Message)) - the package list alone is used" }

    try {
        foreach ($pkg in @(Get-AppxPackage -ErrorAction Stop)) {
            # TWO WAYS TO THE MANIFEST, because the cmdlet cannot be relied on. Probed on
            # win11-app 2026-10-11: Get-AppxPackageManifest returned an object whose
            # .Package.Applications.Application is NULL - the Id came back empty and the element
            # had no attributes at all - while reading AppxManifest.xml straight out of the
            # package's InstallLocation gave `COUNT 1, ID [App], exe=[CalculatorApp.exe]`, i.e.
            # the AUMID Microsoft.WindowsCalculator_8wekyb3d8bbwe!App. An empty Id makes the loop
            # below skip the app, so relying on the cmdlet alone would have silently dropped
            # Calculator - the very app this change exists to surface.
            $appNodes = @()
            try {
                $mf = Get-AppxPackageManifest $pkg -ErrorAction Stop
                $appNodes = @($mf.Package.Applications.Application) | Where-Object { $_ -and $_.Id }
            } catch { }
            if ($appNodes.Count -eq 0 -and $pkg.InstallLocation) {
                try {
                    $mx = Join-Path $pkg.InstallLocation 'AppxManifest.xml'
                    if (Test-Path -LiteralPath $mx) {
                        $x = [xml](Get-Content -LiteralPath $mx -Raw -ErrorAction Stop)
                        $appNodes = @($x.Package.Applications.Application) | Where-Object { $_ -and $_.Id }
                    }
                } catch { LogDebug "manifest of '$($pkg.PackageFamilyName)' unreadable: $($_.Exception.Message)" }
            }
            foreach ($app in $appNodes) {
                if (-not $app.Id) { continue }
                # THE APP'S OWN DECLARATION that it is not a listed app. A UWP manifest marks a
                # background broker, shell host or framework surface with AppListEntry="none", and
                # Windows itself uses exactly this to keep it out of the All-apps list. Honouring
                # it is NOT the "silently dropped most of the apps" failure rejected elsewhere in
                # this file: that was OUR choice to hide real apps, this is the app saying it is
                # not one. MEASURED on win11-app: 106 packages yield 196 application entries, of
                # which 163 are marked none - reporting all 196 would bury the 33 real apps.
                # The count is logged so the exclusion is never silent.
                $ale = $app.VisualElements.AppListEntry
                if ($ale -and ($ale -eq 'none')) { $script:QwtHiddenApps++; continue }
                $aum = $pkg.PackageFamilyName + '!' + $app.Id
                if ($seenAumid.ContainsKey($aum)) { continue }
                $seenAumid[$aum] = $true
                $nm = $app.VisualElements.DisplayName
                # An unresolved 'ms-resource:' indirection is not a name a human can read; the
                # package's own Name is at least recognisable (Microsoft.WindowsCalculator).
                if (-not $nm -or $nm -like 'ms-resource:*') { $nm = $pkg.Name }
                $apps += [PSCustomObject]@{ Name = $nm; AppID = $aum }
            }
        }
    } catch { LogWarning "installed-package enumeration failed: $($_.Exception.Message)" }
    LogInfo "store apps: $($apps.Count) to report, $script:QwtHiddenApps marked AppListEntry=none by their own manifest"

    foreach ($a in $apps) {
        try {
            $aumid = $a.AppID
            if (-not $aumid -or ($aumid -notmatch '!')) { continue }   # a .lnk path has no '!'
            $name = $a.Name
            if (-not $name) { $name = $aumid.Split('!')[-1] }
            $id = $name.Replace(' ', '_').Replace('\', '-')
            # NEVER SILENTLY DROP AN APP. Skipping a clash would reproduce the failure the owner
            # already rejected in this file ("you silently dropped most of the apps and tell me
            # that it is fine?"). An entry the .lnk sweep already reported is genuinely a
            # duplicate and is skipped with a line; a mere NAME clash between two distinct apps is
            # disambiguated so both stay reachable.
            if ($script:EmittedIds.ContainsKey((Get-QwtIdKey $id))) {
                LogDebug "store app '$aumid' already reported as '$id' by the shortcut sweep - not duplicated"
                continue
            }
            if ($script:EmittedNames.ContainsKey((Get-QwtNameKey $name))) {
                $suffix = $aumid.Split('!')[0].Split('.')[-1]
                $name = "$name ($suffix)"
                $id = $name.Replace(' ', '_').Replace('\', '-')
                LogWarning "store app '$aumid' clashes on display name - reported as '$name' so it stays reachable"
            }

            # The AppMap value start-app.ps1 resolves. It is a MONIKER, not a path - that service
            # hands it to explorer, which performs the activation.
            $moniker = 'shell:AppsFolder\' + $aumid
            Set-AppMap (Get-QwtAppMapKey $id) $moniker

            Emit-Entry $id 'Name' $name
            Emit-Entry $id 'Exec' "qubes-rpc-multiplexer qubes.StartApp+$id"
            Emit-Entry $id 'Comment' $aumid
            # Icon: best effort. The package's own logo if we can find a readable file, mapped by
            # hash the same way a shortcut's is, so GetImageRGBA can fetch it. No icon is better
            # than a wrong one, so a miss simply omits the key.
            try {
                $fam = $aumid.Split('!')[0]
                $pk = Get-AppxPackage -PackageFamilyName $fam -ErrorAction Stop | Select-Object -First 1
                if ($pk -and $pk.InstallLocation) {
                    $logo = @(Get-ChildItem -LiteralPath $pk.InstallLocation -Filter '*.png' -Recurse -ErrorAction SilentlyContinue |
                              Where-Object { $_.Name -match 'Logo|Square44|Square150|StoreLogo' } |
                              Sort-Object Length -Descending | Select-Object -First 1)
                    if ($logo) {
                        $h = GetHash($aumid)
                        Set-AppMap $h $logo.FullName
                        Emit-Entry $id 'Icon' $h
                    }
                }
            } catch { }

            $script:EmittedIds[(Get-QwtIdKey $id)] = $true
            $script:EmittedNames[(Get-QwtNameKey $name)] = $true
            if ($script:DefaultStoreAppIds -contains $aumid) { $script:RecommendedIds += (Get-QwtDesktopName $id) }
        } catch {
            LogWarning "store app '$($a.AppID)' could not be reported: $($_.Exception.Message)"
        }
    }
}

Sweep 'AllUsersPrograms'   # "All users" menu
Sweep 'StartMenu'          # Current user menu
SweepStoreApps             # AppsFolder entries, which have no .lnk to sweep

# Pinned Start Menu items
# FIXME: this doesn't work in win10 and there seems to be no official way of getting pinned tiles

# ---------------------------------------------------------------- built-in entries
#
# A freshly installed Windows guest has almost nothing in its Start Menu that the sweep above
# finds, so dom0's application list comes up nearly empty and the qube looks unusable: in seamless
# mode there is no taskbar and no desktop either, so the app menu is the ONLY way in. Report a
# small fixed set that every Windows has, so a new qube is usable the moment it is synced.
#
# The two "(Administrator)" entries launch through the ordinary Windows elevation prompt - see
# start-app.ps1. They deliberately do NOT use any silent-elevation trick: a menu entry that
# quietly hands out admin would be a hole, and since 4.3.11 the consent dialog is an ordinary
# window in dom0, so answering it is normal.
try {
    $edge = @(
        "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe",
        "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe"
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -First 1

    # Icon for the Run Terminal entry: whatever start-app.ps1 will actually launch, so the icon
    # matches the app rather than always showing cmd.exe's.
    $terminalIcon = @(
        (Get-Command 'wt.exe' -ErrorAction SilentlyContinue).Source,
        (Get-Command 'pwsh.exe' -ErrorAction SilentlyContinue).Source,
        "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe",
        "$env:SystemRoot\System32\cmd.exe"
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -First 1

    $builtins = @(
        @{ id = 'notepad';          name = 'Notepad';                            icon = "$env:SystemRoot\System32\notepad.exe";  comment = 'Text editor' }
        @{ id = 'explorer';         name = 'File Explorer';                      icon = "$env:SystemRoot\explorer.exe";          comment = 'Browse files in this qube' }
        @{ id = 'settings';         name = 'Settings';                           icon = "$env:SystemRoot\ImmersiveControlPanel\SystemSettings.exe"; comment = 'Windows settings' }
        # THE TWO FIXED IDS. dom0's per-qube launchers are wired to specific desktop-entry
        # names that qubes-core-agent-linux installs on every Linux qube (app-menu/Makefile:
        # qubes-run-terminal.desktop and qubes-open-file-manager.desktop). A Windows guest
        # emits neither, so those launchers have nothing to point at and simply do nothing -
        # which is the whole reason "Run Terminal" and the file manager did not work here.
        # The IDs must match EXACTLY; the names below are the upstream ones verbatim.
        @{ id = 'qubes-run-terminal';     name = 'Run Terminal';      icon = $terminalIcon;                  comment = 'Terminal - Windows Terminal if installed, otherwise PowerShell or Command Prompt' }
        @{ id = 'qubes-open-file-manager'; name = 'Open File Manager'; icon = "$env:SystemRoot\explorer.exe"; comment = 'Open File Explorer in this qube' }
        @{ id = 'cmd';              name = 'Command Prompt';                     icon = "$env:SystemRoot\System32\cmd.exe";      comment = 'Command Prompt' }
        @{ id = 'cmd-admin';        name = 'Command Prompt (Administrator)';     icon = "$env:SystemRoot\System32\cmd.exe";      comment = 'Command Prompt, elevated - Windows will ask for confirmation' }
        @{ id = 'powershell';       name = 'Windows PowerShell';                 icon = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"; comment = 'Windows PowerShell' }
        @{ id = 'powershell-admin'; name = 'Windows PowerShell (Administrator)'; icon = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"; comment = 'Windows PowerShell, elevated - Windows will ask for confirmation' }
    )
    if ($edge) {
        $builtins += @{ id = 'edge'; name = 'Microsoft Edge'; icon = $edge; comment = 'Web browser' }
    }

    # The sweep ran first, so where a built-in and a real shortcut collide the guest's own shortcut
    # wins - which keeps its localized description, and it launches through AppMap exactly like
    # every other scanned entry.
    foreach ($b in $builtins) {
        $redundant = Test-QwtBuiltinRedundant $b.id $b.name $script:EmittedIds $script:EmittedNames
        if ($redundant) {
            LogDebug "built-in '$($b.id)' already provided by a Start Menu shortcut (same $redundant) - skipping"
            continue
        }
        # The icon source doubles as the AppMap value, exactly like a .lnk path does, so
        # qubes.GetImageRGBA can pull the icon out of the executable.
        $iconSource = $b.icon
        if (-not (Test-Path -LiteralPath $iconSource)) { $iconSource = "$env:SystemRoot\System32\shell32.dll" }
        $hash = GetHash($iconSource)
        Set-AppMap $hash $iconSource
        # start-app.ps1 has its own table for these, but keep the mapping so the lookup path that
        # every other entry uses works for them too.
        Set-AppMap $b.id $iconSource

        Emit-Entry $b.id 'Name' $b.name
        Emit-Entry $b.id 'Exec' "qubes-rpc-multiplexer qubes.StartApp+$($b.id)"
        Emit-Entry $b.id 'Comment' $b.comment
        Emit-Entry $b.id 'Icon' $hash
        $script:EmittedIds[(Get-QwtIdKey $b.id)] = $true
        $script:EmittedNames[(Get-QwtNameKey $b.name)] = $true
        if ($script:DefaultBuiltinIds -contains $b.id) { $script:RecommendedIds += (Get-QwtDesktopName $b.id) }
    }
} catch {
    LogWarning "built-in entries failed: $($_.Exception.Message)"
}

# ---------------------------------------------------------- the recommended default selection
#
# To the LOG, never to stdout: dom0 parses stdout and prints "Warning: ignoring key" for anything
# it does not recognise, so a recommendation on stdout would be noise in the admin's own output.
#
# Everything above is AVAILABLE. This line says which of it is worth having ENABLED on a fresh
# qube, and dom0 is the only place that can be set (qubesappmenus reads `menu-items` on the qube,
# else `default-menu-items` inherited from its template, else shows everything available; it never
# takes a default from the guest). It is a stated prerequisite, like `vmexec` and `qrexec_timeout`
# - we ship nothing into dom0 and run nothing there. docs/QVM-FEATURES.md has the whole story.
try {
    $rec = @($script:RecommendedIds | Sort-Object -Unique)
    $all = $script:EmittedIds.Count
    if ($rec.Count -gt 0) {
        LogInfo "MENU-RECOMMENDATION $($rec.Count) of $all reported entries are the default set (browser, file manager, terminals, Notepad, Office). All $all stay AVAILABLE. qwt-ng sets it in dom0; by hand: qvm-features <qube> menu-items '$($rec -join ' ')'  (or default-menu-items on its template, which new AppVMs inherit)"
    } else {
        LogInfo "MENU-RECOMMENDATION none of the $all reported entries is in the default set"
    }
} catch {
    LogWarning "could not compose the menu recommendation: $($_.Exception.Message)"
}

# ALWAYS 0. See the header: a non-zero exit here is what dom0 turns into
# "qvm-sync-appmenus ... returned non-zero exit status 1", losing the whole application list.
exit 0
