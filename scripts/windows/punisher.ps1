# The Punisher for Windows: what punisher.cmd runs, so what RecompLauncher
# runs on Windows (recomplauncher.json). The build and the game are the same
# as on the Mac: this only makes sure there is an MSYS2 to run punisher.sh in.
#
#   punisher.cmd --prepare --game <disc.iso | extracted folder>
#   punisher.cmd --play    --game <disc.iso | extracted folder>
#
# --prepare
#   1. checks the copy here, before anything is downloaded: an original Xbox
#      disc image (XISO or a full dump) or a folder with default.xbe, and the
#      title ID of its default.xbe (54510018, The Punisher USA);
#   2. finds an MSYS2 with the compiler and the libraries the build needs:
#      the one in PUNISHER_MSYS2 when set, else this game's own copy, else
#      C:\msys64 when it already has every package and no other user of the
#      PC can change it. Otherwise it unpacks its own copy into
#      C:\punisher-recomp-tools\msys64, a folder only this player can change
#      (a pinned MSYS2 base, checked against its SHA-256) and installs the
#      packages there with pacman. An MSYS2 the player keeps for other
#      things is never changed;
#   3. runs punisher.sh --prepare inside it (toolkit, extract, analyse, lift,
#      build), which prints the rest of the progress.
# --play runs punisher.sh --play in the MSYS2 the setup used.
#
# The launcher reads "progress <0..1> <text>" lines and "wrong-input game
# <reason>" from the output; the exit codes are punisher.sh's.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$Root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$TitleId = '54510018'
# MSYS2 base, pinned: https://github.com/msys2/msys2-installer/releases/tag/2026-09-27
$SfxUrl = 'https://github.com/msys2/msys2-installer/releases/download/2026-09-27/msys2-base-x86_64-20260927.sfx.exe'
$SfxSha = 'ad336cccfda47758b5e15cda993fbba421115cb0b126697daef1ee4dfe37209f'
$SfxMB = 43
$NeedGB = 3            # MSYS2 and its packages, besides the build's own 4 GB
# Which MSYS2 the setup used: read again by --play.
$MsysFile = Join-Path $Root 'game\build\.punisher-msys2'

# -- Arguments -----------------------------------------------------------
$Mode = ''; $Game = ''
for ($i = 0; $i -lt $args.Count; $i++) {
    $a = [string]$args[$i]
    if ($a -eq '--prepare') { $Mode = 'prepare' }
    elseif ($a -eq '--play') { $Mode = 'play' }
    elseif ($a -eq '--game') { $i++; if ($i -lt $args.Count) { $Game = [string]$args[$i] } }
    elseif ($a.StartsWith('--game=')) { $Game = $a.Substring(7) }
    elseif ($a -eq '-h' -or $a -eq '--help') { Get-Content $PSCommandPath -TotalCount 25; exit 0 }
    else { [Console]::Out.WriteLine("unknown argument: $a (see --help)"); exit 2 }
}
if (-not $Mode) { [Console]::Out.WriteLine('usage: punisher.cmd --prepare|--play --game <disc.iso | folder>'); exit 2 }
# cmd.exe hands a quoted folder that ends in \ over with a stray quote.
$Game = $Game.Trim().TrimEnd('"')
if ($Game.Length -gt 3) { $Game = $Game.TrimEnd('\', '/') }

$Data = if ($env:RECOMPLAUNCHER_DATA) { $env:RECOMPLAUNCHER_DATA } else { Join-Path $env:APPDATA 'punisher-recomp' }
New-Item -ItemType Directory -Force (Join-Path $Data 'logs') | Out-Null
$Log = Join-Path $Data 'logs\setup.log'

function Say([string]$t) { [Console]::Out.WriteLine($t); [Console]::Out.Flush() }
function Write-Log([string]$t) { [IO.File]::AppendAllText($Log, "$t`r`n") }
function Show-Progress([double]$p, [string]$t) {
    Say ('progress {0} {1}' -f $p.ToString([Globalization.CultureInfo]::InvariantCulture), $t)
}
function Stop-Setup([int]$code, [string]$t) { Say $t; Write-Log "== $t"; exit $code }
function Stop-WrongCopy([string]$t) { Say "wrong-input game $t"; Stop-Setup 40 $t }

# -- The copy ------------------------------------------------------------
function Read-Bytes($fs, [long]$off, [int]$n) {
    if ($n -le 0 -or $off -lt 0 -or $off + $n -gt $fs.Length) { return $null }
    $b = New-Object byte[] $n
    $fs.Position = $off
    $got = 0
    while ($got -lt $n) {
        $k = $fs.Read($b, $got, $n - $got)
        if ($k -le 0) { return $null }
        $got += $k
    }
    return , $b
}

# The title ID in an XBE's certificate: base address at 0x104, certificate
# address at 0x118, title ID 8 bytes into the certificate.
function Get-TitleId($fs, [long]$xbeOff) {
    $h = Read-Bytes $fs $xbeOff 0x120
    if (-not $h -or [Text.Encoding]::ASCII.GetString($h, 0, 4) -ne 'XBEH') { return $null }
    $base = [BitConverter]::ToUInt32($h, 0x104)
    $cert = [BitConverter]::ToUInt32($h, 0x118)
    if ($cert -le $base -or $cert - $base -gt 0x100000) { return $null }
    $t = Read-Bytes $fs ($xbeOff + $cert - $base + 8) 4
    if (-not $t) { return $null }
    return '{0:X8}' -f [BitConverter]::ToUInt32($t, 0)
}

# default.xbe in an XDVDFS root directory: a binary tree of entries (left and
# right child in 4-byte units, start sector, size, attributes, name length,
# name). Every entry is visited, so the tree's sort order doesn't matter.
function Find-DefaultXbe([byte[]]$dir) {
    $todo = New-Object System.Collections.Stack
    $seen = @{}
    $todo.Push(0)
    while ($todo.Count -gt 0) {
        $o = [int]$todo.Pop()
        if ($seen.ContainsKey($o) -or $o + 14 -gt $dir.Length) { continue }
        $seen[$o] = 1
        $left = [BitConverter]::ToUInt16($dir, $o)
        $right = [BitConverter]::ToUInt16($dir, $o + 2)
        if ($left -eq 0xFFFF) { continue }
        $n = $dir[$o + 13]
        if ($o + 14 + $n -le $dir.Length -and
            [Text.Encoding]::ASCII.GetString($dir, $o + 14, $n) -ieq 'default.xbe') {
            return [BitConverter]::ToUInt32($dir, $o + 4)
        }
        if ($left) { $todo.Push([int]$left * 4) }
        if ($right) { $todo.Push([int]$right * 4) }
    }
    return $null
}

function Test-Copy {
    if (-not $Game) { Stop-WrongCopy 'No copy of the game was given. Pick your disc image (.iso) of The Punisher (USA).' }
    $tid = $null
    if (Test-Path -LiteralPath $Game -PathType Container) {
        $x = Join-Path $Game 'default.xbe'
        if (-not (Test-Path -LiteralPath $x -PathType Leaf)) {
            Stop-WrongCopy "That folder has no default.xbe. Pick your disc image (.iso), or the folder with the disc's files in it."
        }
        $fs = [IO.File]::Open($x, 'Open', 'Read', 'ReadWrite')
        try { $tid = Get-TitleId $fs 0 } finally { $fs.Close() }
    } else {
        if (-not (Test-Path -LiteralPath $Game -PathType Leaf)) {
            Stop-WrongCopy "Your copy can no longer be found ($Game). Pick it again."
        }
        # The XDVDFS volume descriptor is 0x10000 into the game partition: at
        # 0 in a trimmed XISO, further in on a full dump (XGD1 0x18300000,
        # XGD2 0xFD90000 or 0x89D80000, XGD3 0x2080000), as in punisher.sh.
        $fs = [IO.File]::Open($Game, 'Open', 'Read', 'ReadWrite')
        try {
            $found = $false
            foreach ($part in 0, 405798912, 265879552, 2312634368, 34078720) {
                $v = Read-Bytes $fs ($part + 65536) 28
                if (-not $v -or [Text.Encoding]::ASCII.GetString($v, 0, 20) -ne 'MICROSOFT*XBOX*MEDIA') { continue }
                $found = $true
                $rootSec = [BitConverter]::ToUInt32($v, 20)
                $rootSize = [BitConverter]::ToUInt32($v, 24)
                $dir = Read-Bytes $fs ($part + [long]$rootSec * 2048) ([Math]::Min($rootSize, 1048576))
                if ($dir) {
                    $sec = Find-DefaultXbe $dir
                    if ($null -ne $sec) { $tid = Get-TitleId $fs ($part + [long]$sec * 2048) }
                }
                break
            }
        } finally { $fs.Close() }
        if (-not $found) {
            Stop-WrongCopy "That file isn't an original Xbox disc image. Pick your disc image (.iso) of The Punisher (USA)."
        }
        if (-not $tid) {
            Stop-WrongCopy "Couldn't read default.xbe from that disc image. Pick your own dump of The Punisher (USA) again."
        }
    }
    if ($tid -ne $TitleId) {
        if (-not $tid) { $tid = '?' }
        Stop-WrongCopy "That's not The Punisher (USA): its title ID is $tid, this port needs $TitleId. Pick your own disc image of The Punisher (USA)."
    }
}

# -- MSYS2 ---------------------------------------------------------------
function Get-Bash([string]$m) { Join-Path $m 'usr\bin\bash.exe' }

function Set-MsysEnv {
    # MSYS2's own environment. A PYTHONHOME or PYTHONPATH from another Python
    # makes MSYS2's load the wrong modules.
    $env:MSYSTEM = 'UCRT64'
    $env:CHERE_INVOKING = '1'
    $env:MSYS2_PATH_TYPE = 'minimal'
    # Carriage returns in a script (a checkout with Windows line endings) are
    # ignored rather than read as part of a command.
    $env:SHELLOPTS = 'igncr'
    Remove-Item Env:PYTHONHOME, Env:PYTHONPATH -ErrorAction SilentlyContinue
}

# scripts/windows/msys.sh <step> in MSYS2 <m>, its output in setup.log. Not
# into this script's output: the gpg agents MSYS2's first start leaves
# running would hold it open after the setup ends. A line every minute, so
# the launcher sees the setup is alive during long downloads.
$script:StepN = 0
# A step's output file into setup.log. MSYS2's core update ends its processes
# from the inside, and one may still hold the file for a moment: read it
# shared, try for a few seconds, and never stop the setup over a log.
function Add-LogFile([string]$f) {
    for ($try = 0; $try -lt 10 -and (Test-Path -LiteralPath $f); $try++) {
        try {
            $fs = [IO.File]::Open($f, 'Open', 'Read', 'ReadWrite, Delete')
            try { $t = (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Close() }
            if ($t) { Write-Log $t }
            Remove-Item -LiteralPath $f -Force -ErrorAction SilentlyContinue
            return
        } catch { Start-Sleep -Milliseconds 500 }
    }
}

function Invoke-MsysStep([string]$m, [string]$step, [double]$p, [string]$text) {
    $script:StepN++
    $out = Join-Path $Data "logs\msys-$($script:StepN)-$step.out"
    $err = Join-Path $Data "logs\msys-$($script:StepN)-$step.err"
    Write-Log "== MSYS2 ($m): $step"
    Set-Location -LiteralPath $Root
    $proc = Start-Process -FilePath (Get-Bash $m) -ArgumentList @('-l', 'scripts/windows/msys.sh', $step) `
        -WorkingDirectory $Root -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
    $null = $proc.Handle    # without it ExitCode stays empty
    $min = 0
    while (-not $proc.WaitForExit(60000)) {
        $min++
        Show-Progress $p "$text (still working, $min min)"
    }
    $proc.WaitForExit()
    foreach ($f in $out, $err) { Add-LogFile $f }
    Write-Log "== $step exit $($proc.ExitCode)"
    return $proc.ExitCode
}

function Test-MsysReady([string]$m) {
    if (-not $m -or -not (Test-Path -LiteralPath (Get-Bash $m))) { return $false }
    return (Invoke-MsysStep $m 'check' 0.02 'Checking MSYS2') -eq 0
}

function Get-Sfx([string]$dst) {
    if (Test-Path -LiteralPath $dst) {
        if ((Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash -ieq $SfxSha) { return }
        Remove-Item -LiteralPath $dst -Force
    }
    $part = "$dst.part"
    Remove-Item -LiteralPath $part -Force -ErrorAction SilentlyContinue
    Write-Log "== download $SfxUrl"
    $curl = Join-Path $env:SystemRoot 'System32\curl.exe'
    $ok = $false
    foreach ($wait in 0, 15, 60) {
        if ($wait) { Start-Sleep -Seconds $wait }
        try {
            if (Test-Path -LiteralPath $curl) {
                & $curl -fsSL --retry 3 -o $part $SfxUrl 2>$null
                $ok = $LASTEXITCODE -eq 0
            } else {
                [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
                Invoke-WebRequest -UseBasicParsing -Uri $SfxUrl -OutFile $part
                $ok = $true
            }
        } catch { $ok = $false; Write-Log "download failed: $_" }
        if ($ok) { break }
    }
    if (-not $ok) { Stop-Setup 42 "Couldn't download MSYS2 (the compiler's environment) from GitHub. Check the internet connection and set the game up again." }
    if ((Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash -ine $SfxSha) {
        Remove-Item -LiteralPath $part -Force
        Stop-Setup 42 "The MSYS2 download didn't match its known checksum, so it wasn't used. Set the game up again; if it keeps happening, check the internet connection."
    }
    Move-Item -LiteralPath $part -Destination $dst -Force
}

# -- Folders only this player can change ------------------------------------
# A folder made in C:\ inherits "Authenticated Users: Modify", so every other
# account on the PC could swap bash.exe or the compiler in it, and the setup
# and Play would then run their program as this player. The build tools are
# used only from a folder that this player, SYSTEM, Administrators or
# TrustedInstaller own and that nobody else can write to.
$script:MeSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$script:TrustedSids = @($script:MeSid, 'S-1-5-18', 'S-1-5-32-544',
    'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
# Write data, append, write attributes, delete, delete children, change the
# permissions, take ownership, and the generic write and all.
$script:WriteMask = [int64](0x2 -bor 0x4 -bor 0x10 -bor 0x40 -bor 0x100 -bor 0x10000 -bor
    0x40000 -bor 0x80000 -bor 0x10000000 -bor 0x40000000)

function Test-PrivateFolder([string]$p) {
    try { $acl = Get-Acl -LiteralPath $p } catch { return $false }
    if ($script:TrustedSids -notcontains $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value) { return $false }
    foreach ($r in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
        if ($r.AccessControlType -ne 'Allow') { continue }
        $sid = $r.IdentityReference.Value
        # CREATOR OWNER only matters to someone who can create here.
        if ($script:TrustedSids -contains $sid -or $sid -eq 'S-1-3-0') { continue }
        if (([int64]$r.FileSystemRights -band $script:WriteMask) -ne 0) { return $false }
    }
    return $true
}

# An MSYS2 (or the folder around ours) and the folders its programs run from.
function Test-PrivateTree([string]$root) {
    foreach ($sub in '', 'msys64', 'usr\bin', 'ucrt64\bin', 'msys64\usr\bin', 'msys64\ucrt64\bin') {
        $p = if ($sub) { Join-Path $root $sub } else { $root }
        if ((Test-Path -LiteralPath $p -PathType Container) -and -not (Test-PrivateFolder $p)) {
            Write-Log "== $p can be changed by other users of this PC"
            return $false
        }
    }
    return $true
}

function New-PrivateAcl {
    $ds = New-Object Security.AccessControl.DirectorySecurity
    $ds.SetAccessRuleProtection($true, $false)
    foreach ($sid in $script:MeSid, 'S-1-5-18', 'S-1-5-32-544') {
        $ds.AddAccessRule((New-Object Security.AccessControl.FileSystemAccessRule(
            (New-Object Security.Principal.SecurityIdentifier($sid)), 'FullControl',
            'ContainerInherit, ObjectInherit', 'None', 'Allow')))
    }
    $ds.SetOwner((New-Object Security.Principal.SecurityIdentifier($script:MeSid)))
    return $ds
}

# <p> as a folder only this player can change, made with that ACL in one
# step. One an earlier setup of ours left open to others may have had its
# programs swapped, so nothing in it is kept, not even the MSYS2 download:
# it is moved aside and deleted (rmdir /s doesn't follow a junction someone
# may have left in it), and MSYS2 is unpacked again from the checked base.
# Someone else's folder is never used.
function Use-PrivateFolder([string]$p) {
    try {
        if ((Test-Path -LiteralPath $p) -and -not (Test-PrivateTree $p) -and
                (Get-Acl -LiteralPath $p).GetOwner([Security.Principal.SecurityIdentifier]).Value -eq $script:MeSid) {
            $old = "$p.untrusted-$([guid]::NewGuid().ToString('N'))"
            Write-Log "== $p was left open to other users by an earlier setup: its files can't be trusted, so it goes ($old) and MSYS2 is set up afresh"
            [IO.Directory]::Move($p, $old)
            # Its own try: Windows PowerShell turns a native program's stderr
            # into an error, which 'Stop' would make end this function.
            try { & "$env:SystemRoot\System32\cmd.exe" /d /c rmdir /s /q "$old" 2>$null } catch { }
            if (Test-Path -LiteralPath $old) { Write-Log "== couldn't delete all of ${old}, which can be deleted by hand" }
        }
        if (-not (Test-Path -LiteralPath $p)) {
            [IO.Directory]::CreateDirectory($p, (New-PrivateAcl)) | Out-Null
        }
        return (Test-PrivateTree $p)
    } catch {
        Write-Log "== $p can't be made private: $_"
        return $false
    }
}

# This game's own MSYS2. The base unpacks into <parent>\msys64, so the parent
# is a folder of ours: with C:\ as the parent it would write over C:\msys64.
# No spaces in the path, which some build tools trip over; when C:\ can't
# hold a private folder of ours, the user's own AppData\Local.
function Get-OwnMsys {
    $parent = Join-Path $env:SystemDrive 'punisher-recomp-tools'
    if (-not (Use-PrivateFolder $parent)) {
        Write-Log "== not using ${parent}, so the build tools go in the user's AppData\Local instead"
        $parent = Join-Path $env:LOCALAPPDATA 'punisher-recomp-tools'
        if (-not (Use-PrivateFolder $parent)) {
            Stop-Setup 41 "Couldn't make a folder for the build tools that only you can change ($parent). setup.log in the logs folder says why."
        }
    }
    return (Join-Path $parent 'msys64')
}

function Install-OwnMsys([string]$m) {
    $parent = Split-Path -Parent $m
    $mark = Join-Path $parent 'installing'
    if (Test-Path -LiteralPath $mark) {
        # An earlier setup stopped while unpacking: start that part over.
        Write-Log "== an earlier MSYS2 install was interrupted: removing $m"
        Remove-Item -LiteralPath $m -Recurse -Force -ErrorAction SilentlyContinue
    }
    if (-not (Test-Path -LiteralPath (Get-Bash $m))) {
        $drive = Get-PSDrive -Name $parent.Substring(0, 1) -ErrorAction SilentlyContinue
        if ($drive -and $drive.Free -lt $NeedGB * 1GB) {
            Stop-Setup 46 "There isn't enough free space on $($parent.Substring(0, 2)): the build's tools (MSYS2) need about $NeedGB GB there. Free some up, then set the game up again."
        }
        [IO.File]::WriteAllText($mark, 'MSYS2 is being installed here')
        Show-Progress 0.02 "Downloading MSYS2, the compiler's environment ($SfxMB MB, the first time only)"
        $sfx = Join-Path $parent 'msys2-base.sfx.exe'
        Get-Sfx $sfx
        Show-Progress 0.03 'Unpacking MSYS2'
        $uout = Join-Path $Data 'logs\msys-unpack.out'
        $uerr = Join-Path $Data 'logs\msys-unpack.err'
        $p = Start-Process -FilePath $sfx -ArgumentList @('-y', "-o$parent") -NoNewWindow -PassThru `
            -RedirectStandardOutput $uout -RedirectStandardError $uerr
        $null = $p.Handle       # without it ExitCode stays empty
        $p.WaitForExit()
        Add-LogFile $uerr
        Remove-Item -LiteralPath $uout -Force -ErrorAction SilentlyContinue
        Write-Log "== unpack exit $($p.ExitCode)"
        if ($p.ExitCode -ne 0 -or -not (Test-Path -LiteralPath (Get-Bash $m))) {
            Stop-Setup 43 "Couldn't unpack MSYS2 into $parent. Set the game up again; setup.log in the logs folder says why."
        }
        Remove-Item -LiteralPath $sfx -Force -ErrorAction SilentlyContinue
        # The first start makes the home folder and pacman's keyring. A fresh
        # base then updates pacman and MSYS2's core first, and that update
        # closes every MSYS2 process, its own shell included: so the first
        # round may "fail", and a second one finishes the update.
        Show-Progress 0.04 'Setting up MSYS2 (the first time only)'
        Invoke-MsysStep $m 'first' 0.04 'Setting up MSYS2' | Out-Null
        Show-Progress 0.05 'Updating MSYS2 (the first time only)'
        Invoke-MsysStep $m 'update-core' 0.05 'Updating MSYS2' | Out-Null
        if ((Invoke-MsysStep $m 'update' 0.05 'Updating MSYS2') -ne 0) {
            Stop-Setup 42 "Couldn't update MSYS2 (its servers may be busy). Check the internet connection and set the game up again; setup.log in the logs folder says why."
        }
        Remove-Item -LiteralPath $mark -Force
    }
    Show-Progress 0.06 'Installing the compiler, CMake, SDL2, Vulkan and Python into MSYS2 (about 1.5 GB, the first time only)'
    if ((Invoke-MsysStep $m 'install' 0.06 'Installing the build tools') -ne 0) {
        Stop-Setup 42 "Couldn't install the build tools into MSYS2 (its servers may be busy). Check the internet connection and set the game up again; setup.log in the logs folder says why."
    }
    if ((Invoke-MsysStep $m 'check' 0.09 'Checking MSYS2') -ne 0) {
        Stop-Setup 43 "The build tools in $m don't work. Delete that folder and set the game up again; setup.log in the logs folder says why."
    }
}

function Select-Msys {
    if ($env:PUNISHER_MSYS2) {
        if (-not (Test-MsysReady $env:PUNISHER_MSYS2)) {
            Stop-Setup 41 "PUNISHER_MSYS2 is $env:PUNISHER_MSYS2, but that MSYS2 lacks the build tools (scripts/windows/msys.sh lists them). Install them, or unset PUNISHER_MSYS2."
        }
        # Picked by hand: used as it is, with a note when others can change it.
        Test-PrivateTree $env:PUNISHER_MSYS2 | Out-Null
        return $env:PUNISHER_MSYS2
    }
    $own = Get-OwnMsys
    if (Test-Path -LiteralPath (Get-Bash $own)) {
        if (-not (Test-MsysReady $own)) { Install-OwnMsys $own }
        return $own
    }
    # An MSYS2 the player installed: C:\msys64 inherits C:\'s "Authenticated
    # Users: Modify" unless its permissions were tightened, so most often
    # this game's own copy is set up instead.
    $sys = Join-Path $env:SystemDrive 'msys64'
    if ((Test-PrivateTree $sys) -and (Test-MsysReady $sys)) { return $sys }
    Install-OwnMsys $own
    return $own
}

# -- Run -----------------------------------------------------------------
function Invoke-Punisher([string]$m) {
    Set-MsysEnv
    Set-Location -LiteralPath $Root
    $a = @('-l', './punisher.sh', "--$Mode")
    if ($Game) { $a += @('--game', $Game) }
    & (Get-Bash $m) @a
    exit $LASTEXITCODE
}

# RecompLauncher starts Play without hiding the console a .cmd opens, so a
# black window would stay up beside the game the whole session. Hide it, but
# only a console made for this run: started by the launcher, and with no one
# attached to it but cmd.exe and this script (not a terminal the player typed
# punisher.cmd into). The setup step already runs without a window.
function Hide-OwnConsole {
    if ($env:RECOMPLAUNCHER -ne '1') { return }
    try {
        Add-Type -Name Con -Namespace PunisherRecomp -MemberDefinition @'
[DllImport("kernel32.dll")] public static extern System.IntPtr GetConsoleWindow();
[DllImport("kernel32.dll")] public static extern uint GetConsoleProcessList(uint[] list, uint count);
[DllImport("user32.dll")] public static extern bool ShowWindow(System.IntPtr h, int cmd);
'@
        $h = [PunisherRecomp.Con]::GetConsoleWindow()
        $ids = New-Object uint32[] 8
        if ($h -ne [IntPtr]::Zero -and [PunisherRecomp.Con]::GetConsoleProcessList($ids, 8) -le 2) {
            [PunisherRecomp.Con]::ShowWindow($h, 0) | Out-Null
        }
    } catch { }
}

Set-MsysEnv
if ($Mode -eq 'play') {
    Hide-OwnConsole
    $m = $null
    if (Test-Path -LiteralPath $MsysFile) { $m = (Get-Content -LiteralPath $MsysFile -TotalCount 1).Trim() }
    if (-not $m -or -not (Test-Path -LiteralPath (Get-Bash $m))) {
        Say "The game isn't built yet. Set it up again on the game's page (the first build takes 10 to 30 minutes)."
        exit 45
    }
    if ($m -ne $env:PUNISHER_MSYS2 -and -not (Test-PrivateTree $m)) {
        Say "The build tools in $m can be changed by other users of this PC, so they aren't run. Set the game up again on the game's page: it moves them to a folder only you can change."
        exit 45
    }
    Invoke-Punisher $m
}

# One setup at a time.
$mutex = New-Object System.Threading.Mutex($false, 'Local\punisher-recomp-prepare')
try { $mine = $mutex.WaitOne(0) } catch [System.Threading.AbandonedMutexException] { $mine = $true }
if (-not $mine) { Stop-Setup 44 'Another setup of The Punisher is running. Wait for it to finish, then try again.' }

[IO.File]::WriteAllText($Log, '')
Remove-Item -Path (Join-Path $Data 'logs\msys-*') -Force -ErrorAction SilentlyContinue
Write-Log "== punisher.ps1 --prepare in $Root"
Show-Progress 0 'Checking your copy'
Test-Copy
Show-Progress 0.01 'Looking for the build tools (MSYS2)'
$m = Select-Msys
Write-Log "== MSYS2: $m"
New-Item -ItemType Directory -Force (Split-Path -Parent $MsysFile) | Out-Null
[IO.File]::WriteAllText($MsysFile, "$m`r`n")
# punisher.sh carries on from here and keeps setup.log.
$env:PUNISHER_PROGRESS_FROM = '0.1'
$env:PUNISHER_SETUP_APPEND = '1'
Invoke-Punisher $m
