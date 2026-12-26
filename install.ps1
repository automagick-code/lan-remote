<#
  lan-remote installer. Run it on each PC; it asks which PC you're on.
  It checks what's already there, installs only what's missing, and is safe to run again.

    Host   = the PC being controlled  (Sunshine + a virtual microphone)
    Client = the PC you sit at        (Moonlight)

  Keep this file plain ASCII and compatible with Windows PowerShell 5.1.
#>
param(
    [ValidateSet('', 'Host', 'Client')] [string] $Role = '',
    [string] $HostName = '',       # Client only: name or IP address of the PC being controlled
    [string] $Release = '',        # Release tag; the newest one when empty
    [switch] $Unattended           # No questions, no browser, no pairing (used by the automatic test)
)

function Invoke-LanRemoteSetup {
    param([string] $Role, [string] $HostName, [string] $Release, [bool] $Unattended)

    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'   # Windows PowerShell downloads crawl with the progress bar on
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $Repo      = 'automagick-code/lan-remote'
    $StateDir  = Join-Path $env:LOCALAPPDATA 'lan-remote'
    $CableUrl  = 'https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack46.zip'
    $CableHash = 'BC44E8974191A5A2427D6C979E2DAB08DBB09925F3F435DFA2F0BA3E45B6EB90'

    function Step($text) { Write-Host "`n==> $text" -ForegroundColor Cyan }
    function Good($text) { Write-Host "    [ok] $text" -ForegroundColor Green }
    function Info($text) { Write-Host "    $text" }
    function Note($text) { Write-Host "    [!] $text" -ForegroundColor Yellow }

    function Invoke-Elevated([string] $File, [string] $Arguments, [string] $WorkDir) {
        # Windows asks for permission here unless this window is already an administrator one
        $p = Start-Process -FilePath $File -ArgumentList $Arguments -WorkingDirectory $WorkDir -Verb RunAs -PassThru -Wait
        return $p.ExitCode
    }

    function Test-MicBuild([string] $Exe) {
        # The official Sunshine doesn't contain this text, so it tells our build apart from it
        if (-not (Test-Path $Exe)) { return $false }
        $text = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($Exe))
        return $text.Contains('Microphone: passthrough active')
    }

    function Get-VirtualMic {
        $devices = Get-CimInstance Win32_SoundDevice | Where-Object { $_.Name -match 'VB-Audio Virtual Cable|Steam Streaming Microphone' }
        if ($devices) { return @($devices)[0].Name }
        $inf = Join-Path ${env:CommonProgramFiles(x86)} 'Steam\drivers\Windows10\x64\SteamStreamingMicrophone.inf'
        if (Test-Path $inf) { return 'Steam (Sunshine adds its microphone the first time you connect)' }
        return $null
    }

    function Get-ReleaseFile([string] $Name) {
        $dir = Join-Path $StateDir "downloads\$Release"
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        foreach ($n in $Name, 'SHA256SUMS.txt') {
            Invoke-WebRequest "https://github.com/$Repo/releases/download/$Release/$n" -OutFile (Join-Path $dir $n) -UseBasicParsing
        }

        $file = Join-Path $dir $Name
        $line = Get-Content (Join-Path $dir 'SHA256SUMS.txt') | Where-Object { $_ -match ('[ *]' + [regex]::Escape($Name) + '$') }
        if (-not $line) { throw "$Name isn't listed in SHA256SUMS.txt." }
        $expected = (@($line)[0] -split '\s+')[0]
        if ((Get-FileHash $file -Algorithm SHA256).Hash -ne $expected) { throw "$Name is damaged (checksum mismatch). Run the installer again." }
        Good "Downloaded and checked $Name"
        return $file
    }

    function Install-VirtualCable {
        $dir = Join-Path $StateDir 'vbcable'
        if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        $zip = Join-Path $dir 'vbcable.zip'
        Invoke-WebRequest $CableUrl -OutFile $zip -UseBasicParsing
        if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $CableHash) { throw 'The VB-CABLE download is not the version this script was checked with.' }
        Expand-Archive $zip -DestinationPath $dir -Force
        if (-not $Unattended) { Note 'Windows will ask whether to install a VB-Audio driver. Choose Install.' }
        $code = Invoke-Elevated (Join-Path $dir 'VBCABLE_Setup_x64.exe') '-i -h' $dir
        for ($i = 0; $i -lt 15; $i++) {
            if (Get-VirtualMic) { Good 'VB-Audio Virtual Cable installed'; return }
            Start-Sleep -Seconds 2
        }
        Note "The virtual cable isn't showing up yet (setup code $code). Restart this PC, then run this installer again."
    }

    function Install-HostPc {
        Step 'Virtual microphone'
        $mic = Get-VirtualMic
        $cableAdded = $false
        if ($mic) { Good "Already here: $mic" }
        else {
            Info 'Not found, so installing VB-Audio Virtual Cable (free, donations welcome)'
            Install-VirtualCable
            $cableAdded = $true
        }

        Step 'Sunshine'
        $exe = Join-Path $env:ProgramFiles 'Sunshine\sunshine.exe'
        $marker = Join-Path $StateDir 'sunshine-release.txt'
        $installed = if (Test-Path $marker) { (Get-Content $marker -Raw).Trim() } else { '' }
        if ($installed -eq $Release -and (Test-MicBuild $exe)) { Good "Already here: $Release" }
        else {
            if (Test-Path $exe) { Info 'Replacing the Sunshine that is already installed. Your settings are kept.' }
            $msi = Get-ReleaseFile 'Sunshine-mic-installer.msi'
            $log = Join-Path $StateDir 'sunshine-install.log'
            $code = Invoke-Elevated 'msiexec.exe' "/i `"$msi`" /qn /norestart /l*v `"$log`"" $StateDir
            if ($code -notin 0, 3010) { throw "Sunshine didn't install (code $code). Details are in $log" }
            if (-not (Test-MicBuild $exe)) { throw "Sunshine installed, but not the version with the microphone. Details are in $log" }
            Set-Content -Path $marker -Value $Release
            Good "Installed $Release"
        }

        $svc = Get-Service SunshineService -ErrorAction SilentlyContinue
        if (-not $svc) { throw 'The Sunshine service is missing. Uninstall Sunshine and run this installer again.' }
        if ($svc.StartType -eq 'Automatic') { Good 'Starts with Windows' } else { Note 'Sunshine is not set to start with Windows' }

        $up = $false
        for ($i = 0; $i -lt 30 -and -not $up; $i++) {
            $tcp = New-Object Net.Sockets.TcpClient
            try { $tcp.Connect('127.0.0.1', 47990); $up = $true } catch { Start-Sleep -Seconds 2 } finally { $tcp.Close() }
        }
        if ($up) { Good 'Running' } else { Note 'Sunshine is not answering yet. Restart this PC, then open Sunshine from the Start menu.' }

        if ($Update) { return }

        $ips = Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' -and $_.InterfaceAlias -notmatch 'vEthernet|VirtualBox|VMware|WSL|Loopback' } | ForEach-Object { $_.IPAddress }

        Step 'What is left for you on this PC'
        Info '1. Sunshine''s settings open in their own window. The first time, Edge warns about the'
        Info '   certificate: click Advanced, then Continue. There is no login, and other PCs cannot'
        Info '   open the settings. Later, open them from the Sunshine icon near the clock.'
        Info '2. Run this same command on the other PC. When it asks for this PC, enter:'
        Write-Host "         $env:COMPUTERNAME" -ForegroundColor White -NoNewline
        Write-Host "   (or $($ips -join ' or '))"
        Info '3. Type the PIN it shows you into the PIN page of that window.'
        if ($cableAdded) {
            Note 'If this PC goes quiet, the new cable became your sound output. Click the speaker icon'
            Note 'and pick your usual output again. A restart finishes the cable setup.'
        }
        if ($up -and -not $Unattended) {
            $edge = Join-Path ${env:ProgramFiles(x86)} 'Microsoft\Edge\Application\msedge.exe'
            if (Test-Path $edge) { Start-Process $edge '--app=https://localhost:47990' } else { Start-Process 'https://localhost:47990' }
        }
    }

    function New-Shortcut([string] $Path, [string] $Target, [string] $Arguments) {
        $s = (New-Object -ComObject WScript.Shell).CreateShortcut($Path)
        $s.TargetPath = $Target
        $s.Arguments = $Arguments
        $s.WorkingDirectory = Split-Path $Target   # Moonlight looks for its settings in the folder it starts in
        $s.Save()
    }

    function Install-ClientPc {
        Step 'Moonlight'
        $dir = Join-Path $env:LOCALAPPDATA 'Programs\Moonlight-mic'
        $exe = Join-Path $dir 'Moonlight.exe'
        $marker = Join-Path $dir 'lan-remote-release.txt'
        $installed = if (Test-Path $marker) { (Get-Content $marker -Raw).Trim() } else { '' }
        if ($installed -eq $Release -and (Test-Path $exe)) { Good "Already here: $Release" }
        else {
            if (Get-Process Moonlight -ErrorAction SilentlyContinue) { throw 'Moonlight is open. Close it and run this installer again.' }
            $zip = Get-ReleaseFile 'Moonlight-mic-portable.zip'
            New-Item -ItemType Directory -Force -Path $dir | Out-Null
            Expand-Archive $zip -DestinationPath $dir -Force   # Replaces program files only, so settings and pairing stay
            Set-Content -Path $marker -Value $Release
            Good "Installed $Release in $dir"
        }

        $ini = Join-Path $dir 'Moonlight Game Streaming Project\Moonlight.ini'
        if (Test-Path $ini) { Good 'Kept your existing settings' }
        else {
            New-Item -ItemType Directory -Force -Path (Split-Path $ini) | Out-Null
            Set-Content -Path $ini -Encoding Ascii -Value @('[General]', 'enablemicrophone=true', 'windowmode=2', 'mouseacceleration=true')
            Good 'Settings: runs in a window, microphone on, mouse set up for desktop use'
        }

        $desktop = [Environment]::GetFolderPath('Desktop')
        New-Shortcut (Join-Path ([Environment]::GetFolderPath('Programs')) 'Moonlight (mic).lnk') $exe ''
        if (-not $HostName -and $Update -and (Get-ChildItem $desktop -Filter 'Control *.lnk')) {
            Good 'Kept your pairing and your desktop shortcut'
            return
        }
        if (-not $HostName -and -not $Unattended) {
            Write-Host ''
            $HostName = (Read-Host '    Name or IP address of the PC you want to control (Enter to skip)').Trim()
        }
        if ($HostName -and $HostName -notmatch '^[A-Za-z0-9._:-]+$') { throw "'$HostName' doesn't look like a PC name or IP address." }

        if (-not $HostName) {
            New-Shortcut (Join-Path $desktop 'Moonlight (mic).lnk') $exe ''
            Good 'Added Moonlight to your desktop'
            Step 'What is left for you on this PC'
            Info 'Open Moonlight, click the other PC, and type the PIN it shows into Sunshine there.'
            return
        }

        New-Shortcut (Join-Path $desktop "Control $($HostName -replace ':', '-').lnk") $exe "stream $HostName Desktop"
        Good "Added 'Control $HostName' to your desktop"
        if ($Unattended) { return }

        Step 'Pairing (only needed once)'
        $pin = '{0:D4}' -f (Get-Random -Minimum 0 -Maximum 10000)
        Info "On $HostName, open Sunshine from the icon near the clock, go to the PIN page and enter:"
        Write-Host "`n         $pin`n" -ForegroundColor White
        Start-Process -FilePath $exe -ArgumentList "pair $HostName --pin $pin" -WorkingDirectory $dir
        Info "Then double-click 'Control $HostName' on your desktop."
        Info 'Ctrl+Alt+Shift+Z frees your mouse. Ctrl+Alt+Shift+Q disconnects.'
        Info 'Ctrl+Alt+Shift+N mutes your microphone.'
    }

    Write-Host "`nlan-remote setup" -ForegroundColor White

    Step 'This PC'
    if ([Environment]::OSVersion.Version.Major -lt 10 -or $env:PROCESSOR_ARCHITECTURE -ne 'AMD64') { throw 'This needs 64-bit Windows 10 or 11 on an Intel or AMD PC, in the normal 64-bit PowerShell.' }
    if ([Environment]::OSVersion.Version.Build -lt 22000) { Note 'This is Windows 10. Sunshine only promises support for Windows 11, so it may not work fully.' }
    if (-not $Release) { $Release = 'build-2' }   # build-3 has a bug: Sunshine restarts when you disconnect
    if (-not $Release) {
        # The "latest" address redirects to the newest release, whose name is the last part
        $page = (Invoke-WebRequest "https://github.com/$Repo/releases/latest" -UseBasicParsing).BaseResponse
        $url = if ($page.ResponseUri) { $page.ResponseUri } else { $page.RequestMessage.RequestUri }   # PowerShell 5.1, then 7
        $Release = $url.Segments[-1].Trim('/')
        if ($url.AbsolutePath -notmatch '/releases/tag/') { throw "Couldn't find a release at https://github.com/$Repo/releases" }
    }
    New-Item -ItemType Directory -Force -Path $StateDir | Out-Null
    Good "Ready to install $Release"

    $Update = $false
    if (-not $Role) {
        # A PC that was set up before keeps its role, so an update has no questions
        $isHost = Test-Path (Join-Path $StateDir 'sunshine-release.txt')
        $isClient = Test-Path (Join-Path $env:LOCALAPPDATA 'Programs\Moonlight-mic\lan-remote-release.txt')
        if ($isHost -xor $isClient) {
            $Role = if ($isHost) { 'Host' } else { 'Client' }
            $Update = $true
            Good "Already set up as $(if ($isHost) { 'the PC you control' } else { 'the PC you sit at' }), so this updates it"
        }
    }
    if (-not $Role) {
        if ($Unattended) { throw 'Choose -Role Host or -Role Client.' }
        Write-Host "`n    Which PC is this?`n      1  The PC I want to control`n      2  The PC I sit at"
        do { $answer = (Read-Host '    Type 1 or 2').Trim() } until ($answer -in '1', '2')
        $Role = @{ '1' = 'Host'; '2' = 'Client' }[$answer]
    }
    if ($Role -eq 'Host') { Install-HostPc } else { Install-ClientPc }
    Write-Host "`nDone.`n" -ForegroundColor Green
}

try {
    Invoke-LanRemoteSetup -Role $Role -HostName $HostName -Release $Release -Unattended $Unattended.IsPresent
} catch {
    # Not 'exit': that would close the window when this runs straight from the command line
    Write-Host "`n[stopped] $($_.Exception.Message)`n" -ForegroundColor Red
    if ($Unattended) { throw }
}
