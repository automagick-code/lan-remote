<#
  lan-remote headless mode. Run it on the PC being controlled.
  It adds a virtual screen that Windows uses when no monitor is connected, so there is always a picture to stream.
  With a monitor connected, that monitor stays the only screen. Run it again to repair or remove it.

  The driver is Virtual Display Driver (MIT licence, signed by SignPath Foundation):
  https://github.com/VirtualDrivers/Virtual-Display-Driver

  Keep this file plain ASCII and compatible with Windows PowerShell 5.1.
#>
param(
    [ValidateSet('', 'Install', 'Remove')] [string] $Action = '',
    [switch] $Unattended           # No questions (used by the automatic test)
)

function Invoke-HeadlessSetup {
    param([string] $Action, [bool] $Unattended)

    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $ScriptUrl  = 'https://raw.githubusercontent.com/automagick-code/lan-remote/main/headless.ps1'
    $DriverUrl  = 'https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.2/VirtualDisplayDriver-x64.Driver.Only.zip'
    $DriverHash = 'CBD79708437D8B431343F602E48CC80806F6D0238930ADAA5E0F5CA26C2F18CE'
    $HardwareId = 'Root\MttVDD'
    $Dir        = Join-Path $env:ProgramFiles 'lan-remote\virtual-screen'   # Only administrators can change files here
    $RegKey     = 'HKLM:\SOFTWARE\MikeTheTech\VirtualDisplayDriver'         # Where the driver looks for its settings folder

    function Step($text) { Write-Host "`n==> $text" -ForegroundColor Cyan }
    function Good($text) { Write-Host "    [ok] $text" -ForegroundColor Green }
    function Info($text) { Write-Host "    $text" }
    function Note($text) { Write-Host "    [!] $text" -ForegroundColor Yellow }

    $me = New-Object Security.Principal.WindowsPrincipal ([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        Write-Host 'Windows will ask for permission, then this continues in a new window.'
        Start-Process powershell.exe -Verb RunAs -ArgumentList "-NoProfile -ExecutionPolicy Bypass -Command `"irm $ScriptUrl | iex; Read-Host 'Press Enter to close'`""
        return
    }

    if (-not ('LanRemote.Screens' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using System.Runtime.InteropServices;

namespace LanRemote {
    public class Screen { public string Name; public bool Virtual; }

    // The Windows calls behind Settings > Display
    public static class Screens {
        [StructLayout(LayoutKind.Sequential)] struct Luid { public uint Low; public int High; }
        [StructLayout(LayoutKind.Sequential)] struct Source { public Luid Adapter; public uint Id, Mode, Status; }
        [StructLayout(LayoutKind.Sequential)] struct Target {
            public Luid Adapter; public uint Id, Mode, Technology, Rotation, Scaling, RefreshNum, RefreshDen, ScanLine; public int Available; public uint Status;
        }
        [StructLayout(LayoutKind.Sequential)] struct Path { public Source Source; public Target Target; public uint Flags; }
        [StructLayout(LayoutKind.Sequential, Size = 64)] struct Mode { public uint Type, Id; public Luid Adapter; }
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] struct TargetName {
            public uint Type, Size; public Luid Adapter; public uint Id, Flags, Technology; public ushort Maker, Product; public uint Connector;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string Friendly;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string DevicePath;
        }
        [DllImport("user32.dll")] static extern int GetDisplayConfigBufferSizes(uint flags, out uint paths, out uint modes);
        [DllImport("user32.dll")] static extern int QueryDisplayConfig(uint flags, ref uint pathCount, [In, Out] Path[] paths, ref uint modeCount, [In, Out] Mode[] modes, IntPtr topology);
        [DllImport("user32.dll")] static extern int SetDisplayConfig(uint pathCount, Path[] paths, uint modeCount, Mode[] modes, uint flags);
        [DllImport("user32.dll")] static extern int DisplayConfigGetDeviceInfo(ref TargetName name);

        static void Query(out Path[] paths, out Mode[] modes) {
            for (int attempt = 0; ; attempt++) {
                uint pathCount, modeCount;
                int error = GetDisplayConfigBufferSizes(2, out pathCount, out modeCount);   // 2 = active screens only
                if (error != 0) throw new Win32Exception(error);
                paths = new Path[pathCount]; modes = new Mode[modeCount];
                error = QueryDisplayConfig(2, ref pathCount, paths, ref modeCount, modes, IntPtr.Zero);
                if (error == 122 && attempt < 5) continue;   // The screens changed between the two calls
                if (error != 0) throw new Win32Exception(error);
                Array.Resize(ref paths, (int)pathCount); Array.Resize(ref modes, (int)modeCount);
                return;
            }
        }

        static Screen Describe(Path path) {
            var name = new TargetName { Type = 2, Size = (uint)Marshal.SizeOf(typeof(TargetName)), Adapter = path.Target.Adapter, Id = path.Target.Id };
            DisplayConfigGetDeviceInfo(ref name);
            bool isVirtual = (name.DevicePath ?? "").IndexOf("#MTT1337#", StringComparison.OrdinalIgnoreCase) >= 0;
            return new Screen { Name = isVirtual ? "virtual screen" : string.IsNullOrEmpty(name.Friendly) ? "monitor" : name.Friendly, Virtual = isVirtual };
        }

        public static Screen[] Active() {
            Path[] paths; Mode[] modes;
            Query(out paths, out modes);
            return paths.Select(Describe).ToArray();
        }

        // Turns the virtual screen off for this set of monitors. Windows remembers that choice per set,
        // so once the monitor is gone and only the virtual screen is left, Windows uses it.
        public static void UseMonitorsOnly() {
            Path[] paths; Mode[] modes;
            Query(out paths, out modes);
            var keep = paths.Where(p => !Describe(p).Virtual).ToArray();
            if (keep.Length == 0 || keep.Length == paths.Length) return;
            int error = SetDisplayConfig((uint)keep.Length, keep, (uint)modes.Length, modes, 0x20 | 0x80 | 0x200 | 0x400);   // use these, apply, save, allow adjustments
            if (error != 0) throw new Win32Exception(error);
        }
    }

    // Adds a device that has no hardware, as Device Manager's "Add legacy hardware" does
    public static class Device {
        [StructLayout(LayoutKind.Sequential)] struct DevInfo { public int Size; public Guid Class; public uint Instance; public IntPtr Reserved; }
        [DllImport("setupapi.dll", SetLastError = true)] static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid cls, IntPtr window);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SetupDiCreateDeviceInfoW(IntPtr list, string name, ref Guid cls, string description, IntPtr window, int flags, ref DevInfo info);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr list, ref DevInfo info, int property, byte[] data, int size);
        [DllImport("setupapi.dll", SetLastError = true)] static extern bool SetupDiCallClassInstaller(int function, IntPtr list, ref DevInfo info);
        [DllImport("setupapi.dll")] static extern bool SetupDiDestroyDeviceInfoList(IntPtr list);
        [DllImport("newdev.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool UpdateDriverForPlugAndPlayDevicesW(IntPtr window, string hardwareId, string inf, int flags, out bool reboot);

        static void Check(bool ok) { if (!ok) throw new Win32Exception(Marshal.GetLastWin32Error()); }

        public static void Create(string hardwareId) {
            var cls = new Guid("4d36e968-e325-11ce-bfc1-08002be10318");   // Display adapters
            IntPtr list = SetupDiCreateDeviceInfoList(ref cls, IntPtr.Zero);
            if (list == new IntPtr(-1)) Check(false);
            try {
                var info = new DevInfo { Size = Marshal.SizeOf(typeof(DevInfo)) };
                Check(SetupDiCreateDeviceInfoW(list, "Display", ref cls, "Virtual Display Driver", IntPtr.Zero, 1, ref info));
                byte[] id = System.Text.Encoding.Unicode.GetBytes(hardwareId + "\0\0");
                Check(SetupDiSetDeviceRegistryPropertyW(list, ref info, 1, id, id.Length));
                Check(SetupDiCallClassInstaller(0x19, list, ref info));
            } finally { SetupDiDestroyDeviceInfoList(list); }
        }

        public static bool InstallDriver(string hardwareId, string inf) {
            bool reboot;
            Check(UpdateDriverForPlugAndPlayDevicesW(IntPtr.Zero, hardwareId, inf, 1, out reboot));
            return reboot;
        }
    }
}
'@
    }

    function Get-VirtualScreen {
        @(Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains $HardwareId })
    }

    function Show-Screens {
        $now = @([LanRemote.Screens]::Active())
        Info "In use now: $(if ($now) { $now.Name -join ', ' } else { 'no screen' })"
    }

    function Remove-VirtualScreen {
        foreach ($d in Get-VirtualScreen) { $null = pnputil.exe /remove-device $d.InstanceId }
        foreach ($f in @(Get-ChildItem "$env:SystemRoot\INF\oem*.inf" | Where-Object { Select-String -LiteralPath $_.FullName -SimpleMatch 'MttVDD.dll' -Quiet })) {
            $null = pnputil.exe /delete-driver $f.Name /uninstall /force
        }
        if (Test-Path $RegKey) { Remove-Item $RegKey -Recurse -Force }
        if (Test-Path $Dir) { Remove-Item $Dir -Recurse -Force }
    }

    function Install-VirtualScreen {
        $temp = Join-Path $env:SystemRoot "Temp\lan-remote-$([guid]::NewGuid())"
        New-Item -ItemType Directory -Force -Path $temp | Out-Null
        $added = $null
        try {
            $zip = Join-Path $temp 'driver.zip'
            Invoke-WebRequest $DriverUrl -OutFile $zip -UseBasicParsing
            if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $DriverHash) { throw 'The driver download is not the version this script was checked with.' }
            Expand-Archive $zip -DestinationPath $temp -Force
            $signature = Get-AuthenticodeSignature (Join-Path $temp 'MttVDD.cat')
            if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch 'CN=SignPath Foundation') { throw "The driver's signature is not valid ($($signature.Status))." }
            Good 'Downloaded the driver and checked it'

            New-Item -ItemType Directory -Force -Path $Dir | Out-Null
            Copy-Item (Join-Path $temp 'vdd_settings.xml') $Dir -Force
            New-Item -Path $RegKey -Force | Out-Null
            Set-ItemProperty -Path $RegKey -Name VDDPATH -Value $Dir

            # Trusting the signer only while installing avoids a prompt now, without accepting its other drivers later
            $store = New-Object Security.Cryptography.X509Certificates.X509Store 'TrustedPublisher', 'LocalMachine'
            $store.Open('ReadWrite')
            if (-not $store.Certificates.Contains($signature.SignerCertificate)) { $store.Add($signature.SignerCertificate); $added = $signature.SignerCertificate }

            if (-not (Get-VirtualScreen)) { [LanRemote.Device]::Create($HardwareId) }
            $reboot = [LanRemote.Device]::InstallDriver($HardwareId, (Join-Path $temp 'MttVDD.inf'))
            Good 'Virtual screen driver installed'
            if ($reboot) { Note 'Windows wants a restart before the virtual screen works.' }
        } finally {
            if ($added) { $store.Remove($added) }
            if ($store) { $store.Close() }
            Remove-Item $temp -Recurse -Force -ErrorAction SilentlyContinue
        }
    }

    Write-Host "`nlan-remote headless mode" -ForegroundColor White
    if ($env:PROCESSOR_ARCHITECTURE -ne 'AMD64' -or [Environment]::OSVersion.Version.Build -lt 19041) { throw 'This needs 64-bit Windows 10 (2004 or newer) or Windows 11 on an Intel or AMD PC, in the normal 64-bit PowerShell.' }

    $installed = @(Get-VirtualScreen | Where-Object { $_.Status -eq 'OK' }).Count -gt 0
    if (-not $Action) {
        $Action = 'Install'
        if ($installed -and -not $Unattended -and (Read-Host "`n    Already set up. Press Enter to check it, or type remove to undo it").Trim() -eq 'remove') { $Action = 'Remove' }
    }

    if ($Action -eq 'Remove') {
        if (-not @([LanRemote.Screens]::Active() | Where-Object { -not $_.Virtual })) { throw 'Connect a monitor first. Without one, removing the virtual screen would leave this PC with no picture.' }
        Step 'Removing the virtual screen'
        Remove-VirtualScreen
        Good 'Removed. This PC needs a monitor again to show a picture.'
        return
    }

    Step 'Virtual screen'
    $before = @([LanRemote.Screens]::Active() | Where-Object { -not $_.Virtual })
    try {
        if ($installed) { Good 'Already here' }
        else {
            Install-VirtualScreen
            for ($i = 0; $i -lt 30 -and -not @([LanRemote.Screens]::Active() | Where-Object { $_.Virtual }); $i++) { Start-Sleep -Milliseconds 500 }
            if (-not @(Get-VirtualScreen | Where-Object { $_.Status -eq 'OK' })) { throw 'The virtual screen did not start.' }
        }

        if ($before) {
            [LanRemote.Screens]::UseMonitorsOnly()
            Start-Sleep -Seconds 3
            $after = @([LanRemote.Screens]::Active())
            if (-not @($after | Where-Object { -not $_.Virtual })) { throw 'Your monitor went dark.' }
            if (@($after | Where-Object { $_.Virtual })) { Note "The virtual screen is still on beside your monitor. In Settings > Display, choose 'Show only' your monitor." }
            else { Good "Your monitor stays the only screen while it's connected" }
        }
        else { Note 'No monitor is connected now. Run this once more with one connected, so Windows prefers it.' }
    } catch {
        Note "$($_.Exception.Message) Undoing it, so your monitor works as before."
        Remove-VirtualScreen
        throw
    }
    Show-Screens

    Step 'Done'
    Info 'Without a monitor, this PC now switches to a virtual 1920 x 1080 screen by itself.'
    Info 'To undo this, run the same command again and type remove.'
}

try {
    Invoke-HeadlessSetup -Action $Action -Unattended $Unattended.IsPresent
} catch {
    Write-Host "`nStopped: $($_.Exception.Message)`n" -ForegroundColor Red
    if ($Unattended) { throw }
}
