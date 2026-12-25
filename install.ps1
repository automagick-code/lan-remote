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

    function Test-SunshineFirewall([string] $Exe) {
        # Ready when Sunshine may receive TCP and UDP on the network in use now. A block rule beats an allow rule,
        # and Windows adds one when someone clicks Cancel on its "allow this app" question.
        $fw = New-Object -ComObject HNetCfg.FwPolicy2
        $now = $fw.CurrentProfileTypes
        $rules = @($fw.Rules | Where-Object { $_.ApplicationName -and [Environment]::ExpandEnvironmentVariables($_.ApplicationName) -eq $Exe -and $_.Direction -eq 1 -and $_.Enabled -and ($_.Profiles -band $now) })
        if ($rules | Where-Object { $_.Action -eq 0 }) { return $false }
        foreach ($protocol in 6, 17) {
            if (-not ($rules | Where-Object { $_.Protocol -in $protocol, 256 -and ($_.Profiles -band $now) -eq $now })) { return $false }
        }
        return $true
    }

    function Test-BlockAll {
        $fw = New-Object -ComObject HNetCfg.FwPolicy2
        foreach ($type in 1, 2, 4) {
            if (($fw.CurrentProfileTypes -band $type) -and $fw.FirewallEnabled($type) -and $fw.BlockAllInboundTraffic($type)) { return $true }
        }
        return $false
    }

    function Get-PublicNetwork {
        $lan = @(Get-LanAddress).InterfaceIndex
        Get-NetConnectionProfile -ErrorAction SilentlyContinue | Where-Object { $_.InterfaceIndex -in $lan -and $_.NetworkCategory -eq 'Public' }
    }

    function Repair-PublicNetwork {
        # Public makes Windows hide this PC from others. Only the person can say whether the network is theirs.
        foreach ($net in @(Get-PublicNetwork)) {
            Note "Windows treats the network '$($net.Name)' as Public, which can stop the other PC from connecting."
            $answer = if ($Unattended) { 'n' } else { Read-Host '    Is this your own home network, where you trust every device? Type y to set it to Private (y/N)' }
            if ($answer -match '^\s*y') {
                $null = Invoke-Elevated 'powershell.exe' "-NoProfile -Command `"Set-NetConnectionProfile -InterfaceIndex $($net.InterfaceIndex) -NetworkCategory Private`"" $StateDir
                if (@(Get-PublicNetwork).InterfaceIndex -notcontains $net.InterfaceIndex) { Good 'Set to Private'; continue }
                Note "That didn't work."
            }
            Info 'Left as Public. If the other PC cannot connect, and only on your own network, set it to Private in'
            Info 'Windows Settings > Network & internet > the properties of this connection.'
        }
    }

    function Repair-SunshineFirewall([string] $Exe) {
        Repair-PublicNetwork
        if (Test-SunshineFirewall $Exe) { Good 'Windows Firewall lets the other PC in' }
        else {
            Info 'Windows Firewall is blocking Sunshine, so fixing its rules'
            $netsh = 'netsh advfirewall firewall'
            $add = "$netsh add rule name=Sunshine dir=in action=allow program=`"$Exe`" enable=yes profile=any protocol"
            $null = Invoke-Elevated 'cmd.exe' "/c `"$netsh delete rule name=all program=`"$Exe`" & $add=tcp & $add=udp`"" $StateDir
            if (Test-SunshineFirewall $Exe) { Good 'Windows Firewall now lets the other PC in' }
            else { Note "Windows Firewall still blocks Sunshine. In Windows Security, open 'Allow an app through firewall' and allow $Exe" }
        }

        if (Test-BlockAll) {
            Note 'Windows Firewall is set to block ALL incoming connections on this network, even from allowed apps.'
            $answer = if ($Unattended) { 'y' } else { Read-Host '    Let allowed apps like Sunshine through? Everything else stays blocked. (Y/n)' }
            if ($answer -notmatch '^\s*n') { $null = Invoke-Elevated 'netsh.exe' 'advfirewall set currentprofile firewallpolicy blockinbound,allowoutbound' $StateDir }
            if (Test-BlockAll) { Note 'It is still on, so the other PC cannot connect. In Windows Security > Firewall, open the active network and untick it.' }
            else { Good 'Allowed apps can now receive connections' }
        }
        $other = @(Get-CimInstance -Namespace root/SecurityCenter2 -ClassName FirewallProduct -ErrorAction SilentlyContinue)
        if ($other) { Note "$($other[0].displayName) has its own firewall. If the other PC can't connect, allow Sunshine there too." }
        Show-Vpn
    }

    function Get-Vpn {
        Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object { $_.Status -eq 'Up' -and "$($_.Name) $($_.InterfaceDescription)" -match 'VPN|WireGuard|Wintun|TAP-Windows' }
    }

    function Show-Vpn {
        $vpn = @(Get-Vpn)
        if ($vpn) { Note "A VPN is on ($($vpn.Name -join ', ')). Many VPNs block other PCs on your network. Turn it off, or allow LAN connections in its settings." }
    }

    function Get-LanAddress {
        $vpn = @(Get-Vpn).ifIndex
        Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.InterfaceIndex -notin $vpn -and $_.IPAddress -notmatch '^(127\.|169\.254\.)' -and $_.InterfaceAlias -notmatch 'vEthernet|VirtualBox|VMware|WSL|Loopback' }
    }

    function Test-SameNetwork([string] $Address) {
        $bits = { param($ip) $b = ([Net.IPAddress]$ip).GetAddressBytes(); [Array]::Reverse($b); [BitConverter]::ToUInt32($b, 0) }
        foreach ($m in @(Get-LanAddress)) {
            $size = [math]::Pow(2, 32 - $m.PrefixLength)
            if ([math]::Floor((& $bits $Address) / $size) -eq [math]::Floor((& $bits $m.IPAddress) / $size)) { return $true }
        }
        return $false
    }

    function Test-Port([string[]] $Addresses, [int] $Port, [int] $WaitMs) {
        # Tries every address at the same time and returns the ones that answer
        $tries = foreach ($a in $Addresses) {
            $tcp = New-Object Net.Sockets.TcpClient
            [pscustomobject]@{ Address = $a; Tcp = $tcp; Task = $tcp.ConnectAsync($a, $Port) }
        }
        $until = (Get-Date).AddMilliseconds($WaitMs)
        while ((Get-Date) -lt $until -and @($tries | Where-Object { -not $_.Task.IsCompleted }).Count) { Start-Sleep -Milliseconds 50 }
        foreach ($t in $tries) {
            if ($t.Task.Status -eq 'RanToCompletion') { $t.Address }
            $t.Tcp.Close()
        }
    }

    function Get-SunshinePc([string] $Address, [int] $Port) {
        # Sunshine tells anyone its name here; nothing else is possible without pairing
        try {
            $text = (Invoke-WebRequest "http://${Address}:$Port/serverinfo" -UseBasicParsing -TimeoutSec 5).Content
            if ($text -is [byte[]]) { $text = [Text.Encoding]::UTF8.GetString($text) }   # Sunshine doesn't say it is text
            $info = [xml]$text
            if ($info.root.hostname) { return [pscustomobject]@{ Name = $info.root.hostname; Address = $Address; Port = $Port } }
        } catch { }
    }

    function Find-SunshinePc([switch] $IncludeThisPc) {
        $mine = @(Get-LanAddress)
        $all = foreach ($m in $mine) {
            $base = $m.IPAddress -replace '\.\d+$', ''   # The 254 addresses next to ours, which covers home networks
            1..254 | ForEach-Object { "$base.$_" }
        }
        $all = @($all | Select-Object -Unique | Where-Object { $IncludeThisPc -or $_ -notin $mine.IPAddress })
        if ($all) { Test-Port $all 47989 2500 | ForEach-Object { Get-SunshinePc $_ 47989 } }
    }

    function Get-Target([string] $Name) {
        $target, $port = $Name -split ':'
        $ips = @(if ($target -match '^\d+\.\d+\.\d+\.\d+$') { $target } else {
            foreach ($n in $target, "$target.local") {
                try { [Net.Dns]::GetHostAddresses($n) | Where-Object { $_.AddressFamily -eq 'InterNetwork' } | ForEach-Object { $_.ToString() } } catch { }
            }
        }) | Select-Object -Unique
        return [pscustomobject]@{ Name = $target; Port = $(if ($port) { [int]$port } else { 47989 }); Addresses = @($ips) }
    }

    function Resolve-SunshinePc([string] $Name) {
        # Every PC that fits: by name or address first, then by searching the network
        if ($Name) {
            $target = Get-Target $Name
            if ($target.Addresses) {
                foreach ($ip in @(Test-Port $target.Addresses $target.Port 4000)) {
                    $pc = Get-SunshinePc $ip $target.Port
                    if ($pc) { return $pc }
                }
            }
            Find-SunshinePc | Where-Object { $_.Name -eq $target.Name } | Select-Object -First 1
        }
        else { Find-SunshinePc }
    }

    function Show-WhyNot([string] $Name) {
        $target = if ($Name) { Get-Target $Name }
        $ips = @(if ($target) { $target.Addresses })
        $mine = @(Get-LanAddress).IPAddress -join ' or '
        # Windows remembers the network card of every PC it has just reached, even if that PC refused to talk
        $near = @(if ($ips) { Get-NetNeighbor -IPAddress $ips -ErrorAction SilentlyContinue | Where-Object { $_.State -in 'Reachable', 'Stale', 'Delay', 'Probe' } })
        if ($near) {
            Note "$Name is on your network, but it isn't letting this PC reach Sunshine."
            Info 'Run this installer again on that PC. It checks for a network set to Public, repairs Windows Firewall and names anything else in the way.'
            Info 'If that PC has already passed that check, the cause is a VPN or security app on this PC.'
        }
        elseif ($ips -and -not @($ips | Where-Object { Test-SameNetwork $_ })) {
            Note "The two PCs are on different networks: this one is $mine and the other is $($ips -join ' or ')."
            Info 'Connect both to the same Wi-Fi or router, not a guest network or a second router.'
        }
        elseif ($ips) {
            Note "Nothing answers at $($ips -join ' or '), although it is on the same network as this PC ($mine)."
            Info 'Either the other PC is asleep, or the Wi-Fi keeps its devices apart. That is normal for guest Wi-Fi, and'
            Info "routers call it 'AP isolation' or 'client isolation'. An Ethernet cable between the two PCs also gets around it."
        }
        else {
            if ($Name) { Note "No PC called $Name answers on this network." } else { Note 'No PC with Sunshine answers on this network.' }
            Info "This PC is $mine. Check that the other PC is awake, on the same network, and shows an address that starts the same way."
        }
        Show-Vpn
    }

    function Test-Key {
        try { $pressed = [Console]::KeyAvailable; while ([Console]::KeyAvailable) { $null = [Console]::ReadKey($true) }; return $pressed } catch { return $false }
    }

    function Select-SunshinePc([string] $Name) {
        while ($true) {
            if ($Name -and $Name -notmatch '^[A-Za-z0-9._-]+(:\d+)?$') { Note "'$Name' doesn't look like a PC name or IP address." }
            else {
                Info "Looking for $(if ($Name) { $Name } else { 'the PC you want to control' })"
                $found = @(Resolve-SunshinePc $Name)
                if ($found.Count -eq 0) {
                    Show-WhyNot $Name
                    if ($Unattended) { return }
                    Info 'Still trying. As soon as the other PC answers, this carries on by itself.'
                    Info 'Press any key to type its name or address instead.'
                    while ($found.Count -eq 0 -and -not (Test-Key)) {
                        Start-Sleep -Seconds 2
                        $found = @(Resolve-SunshinePc $Name)
                    }
                }
                if ($found.Count -eq 1) { return $found[0] }
                if ($found) { Info "Found several: $(($found | ForEach-Object { "$($_.Name) ($($_.Address))" }) -join ', ')" }
            }
            if ($Unattended) { return }
            Write-Host ''
            $Name = (Read-Host "    Type the other PC's name or IP address, press Enter to search, or type skip").Trim()
            if ($Name -eq 'skip') { return }
        }
    }

    function Test-Paired([string] $Ini, [string] $Name) {
        if (-not (Test-Path $Ini)) { return $false }
        $lines = @(Get-Content $Ini)
        foreach ($l in $lines) {
            if ($l -match '^(\d+)\\hostname=(.+)$' -and $Matches[2] -eq $Name) {
                $n = $Matches[1]
                if ($lines -match "^$n\\srvcert=.*BEGIN CERTIFICATE") { return $true }
            }
        }
        return $false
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

        Repair-SunshineFirewall $exe
        $ips = @(Get-LanAddress).IPAddress

        Step 'What is left for you on this PC'
        Info '1. Sunshine''s settings open in their own window. The first time, Edge warns about the'
        Info '   certificate: click Advanced, then Continue. There is no login, and other PCs cannot'
        Info '   open the settings. Later, open them from the Sunshine icon near the clock.'
        Info '2. Run this same command on the other PC. It looks for this PC by itself. If it asks, enter:'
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
        Step 'The PC you want to control'
        $pc = Select-SunshinePc $HostName
        if (-not $pc) {
            New-Shortcut (Join-Path $desktop 'Moonlight (mic).lnk') $exe ''
            Good 'Added Moonlight to your desktop'
            Note 'Not connected to another PC yet. Run this installer again when the other PC is ready.'
            return
        }
        Good "Found $($pc.Name) at $($pc.Address), and Sunshine is answering"
        $HostName = $pc.Name

        New-Shortcut (Join-Path $desktop "Control $HostName.lnk") $exe "stream $HostName Desktop"
        Good "Added 'Control $HostName' to your desktop"

        Step 'Pairing (only needed once)'
        if (Test-Paired $ini $HostName) { Good "Already paired with $HostName" }
        else {
            $pin = '{0:D4}' -f (Get-Random -Minimum 0 -Maximum 10000)
            $address = if ($pc.Port -eq 47989) { $pc.Address } else { "$($pc.Address):$($pc.Port)" }
            $moonlight = Start-Process -FilePath $exe -ArgumentList "pair $address --pin $pin" -WorkingDirectory $dir -PassThru
            Info "On $HostName, open Sunshine from the icon near the clock, go to the PIN page and enter:"
            Write-Host "`n         $pin`n" -ForegroundColor White
            Info 'It works for 5 minutes. Leave the Moonlight window open. Waiting...'
            while (-not $moonlight.HasExited -and -not (Test-Paired $ini $HostName)) { Start-Sleep -Seconds 1 }
            Start-Sleep -Seconds 1
            if (-not (Test-Paired $ini $HostName)) {
                Note 'Pairing did not finish. Run this installer again to get a new PIN.'
                return
            }
            Good "Paired with $HostName"
        }
        Info "Double-click 'Control $HostName' on your desktop."
        Info 'Ctrl+Alt+Shift+Z frees your mouse. Ctrl+Alt+Shift+Q disconnects.'
        Info 'Ctrl+Alt+Shift+N mutes your microphone.'
    }

    Write-Host "`nlan-remote setup" -ForegroundColor White

    Step 'This PC'
    if ([Environment]::OSVersion.Version.Major -lt 10 -or $env:PROCESSOR_ARCHITECTURE -ne 'AMD64') { throw 'This needs 64-bit Windows 10 or 11 on an Intel or AMD PC, in the normal 64-bit PowerShell.' }
    if ([Environment]::OSVersion.Version.Build -lt 22000) { Note 'This is Windows 10. Sunshine only promises support for Windows 11, so it may not work fully.' }
    if (-not $Release) {
        # The "latest" address redirects to the newest release, whose name is the last part
        $page = (Invoke-WebRequest "https://github.com/$Repo/releases/latest" -UseBasicParsing).BaseResponse
        $url = if ($page.ResponseUri) { $page.ResponseUri } else { $page.RequestMessage.RequestUri }   # PowerShell 5.1, then 7
        $Release = $url.Segments[-1].Trim('/')
        if ($url.AbsolutePath -notmatch '/releases/tag/') { throw "Couldn't find a release at https://github.com/$Repo/releases" }
    }
    New-Item -ItemType Directory -Force -Path $StateDir | Out-Null
    Good "Ready to install $Release"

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
