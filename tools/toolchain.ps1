<#
The compiler for a PC without Visual Studio (docs/PACKAGING.md). Used by tools\setup.ps1 (dot-sourced).

Get-Toolchain fetches the files of tools\toolchain.txt from Microsoft into one folder of the game: clang-cl, lld, CMake, Ninja,
the C++ library and the Windows SDK. Nothing is installed in Windows and no administrator rights are needed. The packages are
zips, and only the parts with the needed files are fetched. Every file is checked against its SHA-256 before it is kept.
Only call it when the player has accepted Microsoft's licences.
#>
$ToolchainList = Join-Path $PSScriptRoot 'toolchain.txt'

# The oldest clang the game is built with. 19.1.5 (Visual Studio 2022) built a game that crashed at the start (issue 9).
$OldestClang = 22

# The major version of a clang-cl, 0 if it does not say.
function Get-ClangMajor([string]$Path) {
    try { if ("$(& $Path --version)" -match 'clang version (\d+)\.') { return [int]$Matches[1] } } catch {}
    return 0
}

function Test-Toolchain([string]$Folder) {
    $stamp = Join-Path $Folder 'complete.txt'
    (Test-Path -LiteralPath $stamp) -and
        (Get-Content -LiteralPath $stamp -TotalCount 1) -eq (Get-FileHash -LiteralPath $ToolchainList -Algorithm SHA256).Hash
}

# Bytes <from> to <from + count - 1> of a file on the server, or $null when this try failed.
function Read-Part([string]$Url, [long]$From, [int]$Count) {
    $response = $null
    try {
        $request = [Net.HttpWebRequest]::Create($Url)
        $request.Timeout = $request.ReadWriteTimeout = 60000
        $request.AddRange($From, $From + $Count - 1)
        $response = $request.GetResponse()
        if ([int]$response.StatusCode -ne 206) { throw 'the server sent the whole file' }
        $data = New-Object byte[] $Count
        $stream = $response.GetResponseStream()
        $have = 0
        while ($have -lt $Count) {
            $n = $stream.Read($data, $have, $Count - $have)
            if ($n -le 0) { throw 'the connection ended early' }
            $have += $n
        }
        return , $data
    } catch {
        $script:ToolchainError = $_.Exception.GetBaseException().Message
        return $null
    } finally { if ($response) { $response.Close() } }
}

# <Report> gets a number from 0 to 1 and a text. Throws with a reason a player can act on.
function Get-Toolchain([string]$Folder, [scriptblock]$Report) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $stamp = Join-Path $Folder 'complete.txt'
    if (Test-Path -LiteralPath $stamp) { Remove-Item -LiteralPath $stamp }
    # neighbours in a package are fetched together, up to 8 MB at a time
    $parts = New-Object Collections.Generic.List[object]
    $url = $part = $null
    $total = 0L
    foreach ($l in [IO.File]::ReadAllLines($ToolchainList)) {
        if ($l.StartsWith('#') -or $l.StartsWith("msc-version`t")) { continue }
        $f = $l.Split("`t")
        if ($f[0] -eq 'package') { $url = $f[3]; $part = $null; continue }
        $at = [long]$f[0]; $span = [int]$f[1]
        if (-not $part -or $at -gt $part.end + 32KB -or $at + $span - $part.at -gt 8MB) {
            $part = [pscustomobject]@{ url = $url; at = $at; end = $at; files = New-Object Collections.Generic.List[object] }
            $parts.Add($part)
        }
        $part.files.Add($f)
        $part.end = $at + $span
    }
    foreach ($p in $parts) { $total += $p.end - $p.at }
    $free = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($Folder)).AvailableFreeSpace
    if ($free -lt 1GB) { throw 'The drive needs 1 GB free for the compiler.' }
    $sha = [Security.Cryptography.SHA256]::Create()
    $done = 0L
    foreach ($p in $parts) {
        & $Report ($done / $total) ('Downloading the compiler from Microsoft: {0:0} of {1:0} MB' -f ($done / 1e6), ($total / 1e6))
        # what an interrupted set-up already fetched stays
        $missing = $false
        foreach ($f in $p.files) {
            $i = New-Object IO.FileInfo (Join-Path $Folder $f[6])
            if (-not $i.Exists -or $i.Length -ne [long]$f[3]) { $missing = $true; break }
            $s = $i.OpenRead()
            try { $hash = [BitConverter]::ToString($sha.ComputeHash($s)) } finally { $s.Close() }
            if ($hash.Replace('-', '') -ne $f[5]) { $missing = $true; break }
        }
        if ($missing) {
            $data = $null
            foreach ($wait in 0, 2, 5, 15) {
                if ($wait) { Start-Sleep -Seconds $wait }
                $data = Read-Part $p.url $p.at ([int]($p.end - $p.at))
                if ($data) { break }
            }
            if (-not $data) { throw "The compiler could not be downloaded from Microsoft ($script:ToolchainError). Check the internet connection, then press Set Up again: it goes on where it stopped." }
            foreach ($f in $p.files) {
                $o = [int]([long]$f[0] - $p.at)
                if ([BitConverter]::ToUInt32($data, $o) -ne 0x04034b50) { throw "Microsoft's package has changed: $($f[6]) is not where it was. A newer release of the game may know the new one; installing Visual Studio works too." }
                $o += 30 + [BitConverter]::ToUInt16($data, $o + 26) + [BitConverter]::ToUInt16($data, $o + 28)
                $full = New-Object byte[] ([int]$f[3])
                $in = New-Object IO.MemoryStream $data, $o, ([int]$f[2])
                if ($f[4] -eq '8') { $in = New-Object IO.Compression.DeflateStream $in, ([IO.Compression.CompressionMode]::Decompress) }
                $have = 0
                while ($have -lt $full.Length) {
                    $n = $in.Read($full, $have, $full.Length - $have)
                    if ($n -le 0) { break }
                    $have += $n
                }
                $in.Dispose()
                if ([BitConverter]::ToString($sha.ComputeHash($full)).Replace('-', '') -ne $f[5]) { throw "$($f[6]) arrived damaged from Microsoft's server. Press Set Up again." }
                $to = Join-Path $Folder $f[6]
                [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($to))
                [IO.File]::WriteAllBytes($to, $full)
            }
        }
        $done += $p.end - $p.at
    }
    [IO.File]::WriteAllText($stamp, (Get-FileHash -LiteralPath $ToolchainList -Algorithm SHA256).Hash)
}

# Dolphin's own DolphinTool.exe, for a disc image on a PC without Dolphin: one official release, from Dolphin's server, checked
# against its SHA-256. Only this program is kept of it. <CMake> unpacks it (.7z). Returns its path; throws like Get-Toolchain.
$DolphinRelease = @{
    version = '2609b'; size = 20028240
    url = 'https://dl.dolphin-emu.org/releases/2609b/dolphin-2609b-x64.7z'
    sha256 = '926eb7594d885b4fba8fd9807058d90618efab4b3d75d1ef297022ba14925133'
}
function Get-DolphinTool([string]$Folder, [string]$CMake, [scriptblock]$Report) {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $r = $DolphinRelease
    $exe = Join-Path $Folder "DolphinTool-$($r.version).exe"
    if (Test-Path -LiteralPath $exe) { return $exe }
    [void][IO.Directory]::CreateDirectory($Folder)
    $all = New-Object byte[] $r.size
    for ($at = 0; $at -lt $r.size; $at += 4MB) {
        & $Report ($at / $r.size) ("Downloading Dolphin's disc tool: {0:0} of {1:0} MB" -f ($at / 1e6), ($r.size / 1e6))
        $data = $null
        foreach ($wait in 0, 2, 5, 15) {
            if ($wait) { Start-Sleep -Seconds $wait }
            $data = Read-Part $r.url $at ([int][Math]::Min(4MB, $r.size - $at))
            if ($data) { break }
        }
        if (-not $data) { throw "Dolphin's disc tool could not be downloaded from dolphin-emu.org ($script:ToolchainError)." }
        $data.CopyTo($all, $at)
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    if ([BitConverter]::ToString($sha.ComputeHash($all)).Replace('-', '') -ne $r.sha256) { throw "Dolphin's disc tool arrived damaged from dolphin-emu.org." }
    $tmp = Join-Path $Folder 'unpack'
    if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
    [void][IO.Directory]::CreateDirectory($tmp)
    [IO.File]::WriteAllBytes((Join-Path $tmp 'dolphin.7z'), $all)
    Push-Location -LiteralPath $tmp
    try { & $CMake -E tar xf dolphin.7z -- Dolphin-x64/DolphinTool.exe | Out-Null } finally { Pop-Location }
    if (-not (Test-Path -LiteralPath "$tmp\Dolphin-x64\DolphinTool.exe")) { throw "Dolphin's disc tool could not be unpacked." }
    Move-Item -LiteralPath "$tmp\Dolphin-x64\DolphinTool.exe" -Destination $exe
    Remove-Item -LiteralPath $tmp -Recurse -Force
    return $exe
}

# This process, and what it starts, compiles with the tools in <Folder> alone.
function Enter-Toolchain([string]$Folder) {
    $version = (Select-String -LiteralPath $ToolchainList -Pattern "^msc-version`t(.+)$" | Select-Object -First 1).Matches[0].Groups[1].Value
    foreach ($v in 'VCINSTALLDIR', 'VCToolsInstallDir', 'VSINSTALLDIR', 'WindowsSdkDir', '_CL_', 'LINK', '_LINK_') { [Environment]::SetEnvironmentVariable($v, $null) }
    $env:PATH = "$Folder\bin;$Folder\cmake\bin;$env:SystemRoot\System32;$env:SystemRoot"
    $env:INCLUDE = "$Folder\crt\include;$Folder\sdk\include\ucrt;$Folder\sdk\include\um;$Folder\sdk\include\shared"
    $env:LIB = "$Folder\crt\lib;$Folder\sdk\lib\ucrt\x64;$Folder\sdk\lib\um\x64"
    $env:CL = "-fms-compatibility-version=$version"  # clang-cl otherwise asks the cl.exe of Visual Studio
}
