# Duke Nukem 1+2 Remastered launcher for Windows (runs the game in the DukeNukem12 WSL2 distro).
# Also bridges an XInput (Xbox-style) controller into the game, since WSL can't see USB gamepads.
param(
    [string]$Distro = "DukeNukem12",
    [int]$Port = 47812
)
$ErrorActionPreference = "Stop"

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class XInput {
    [StructLayout(LayoutKind.Sequential)]
    public struct GAMEPAD { public ushort wButtons; public byte bLeftTrigger; public byte bRightTrigger;
                            public short sThumbLX; public short sThumbLY; public short sThumbRX; public short sThumbRY; }
    [StructLayout(LayoutKind.Sequential)]
    public struct STATE { public uint dwPacketNumber; public GAMEPAD Gamepad; }
    [DllImport("xinput1_4.dll", EntryPoint = "XInputGetState")]
    public static extern uint GetState(uint index, out STATE state);
}
"@

if (-not (& wsl.exe -l -q | ForEach-Object { $_ -replace "`0", "" } | Where-Object { $_.Trim() -eq $Distro })) {
    [void][System.Reflection.Assembly]::LoadWithPartialName("System.Windows.Forms")
    [System.Windows.Forms.MessageBox]::Show("WSL distro '$Distro' is not installed. Run Install.cmd first.", "Duke Nukem 1+2") | Out-Null
    exit 1
}

$game = Start-Process -FilePath "wsl.exe" -ArgumentList @("-d", $Distro, "-u", "duke", "--", "/opt/duke/duke12-wsl.sh") `
                      -WindowStyle Hidden -PassThru

# XInput -> SDL GameController button bits (A,B,X,Y,BACK,GUIDE,START,LSTICK,RSTICK,LB,RB,UP,DOWN,LEFT,RIGHT)
$map = @(
    @(0x1000, 0), @(0x2000, 1), @(0x4000, 2), @(0x8000, 3), @(0x0020, 4), @(0x0010, 6),
    @(0x0040, 7), @(0x0080, 8), @(0x0100, 9), @(0x0200, 10),
    @(0x0001, 11), @(0x0002, 12), @(0x0004, 13), @(0x0008, 14)
)

function Get-Packet {
    $buttons = [uint32]0; $axes = [int16[]](0, 0, 0, 0, 0, 0)
    for ($i = 0; $i -lt 4; $i++) {
        $st = New-Object XInput+STATE
        if ([XInput]::GetState($i, [ref]$st) -eq 0) {
            $g = $st.Gamepad
            foreach ($m in $map) { if ($g.wButtons -band $m[0]) { $buttons = $buttons -bor ([uint32]1 -shl $m[1]) } }
            # SDL's Y axes point down; XInput's point up.
            $axes = [int16[]]@($g.sThumbLX, [Math]::Min(32767, -[int]$g.sThumbLY),
                               $g.sThumbRX, [Math]::Min(32767, -[int]$g.sThumbRY),
                               [int16]($g.bLeftTrigger * 32767 / 255), [int16]($g.bRightTrigger * 32767 / 255))
            break
        }
    }
    $ms = New-Object System.IO.MemoryStream
    $w = New-Object System.IO.BinaryWriter($ms)
    $w.Write([uint32]0x31444150); $w.Write($buttons)
    foreach ($a in $axes) { $w.Write([int16]$a) }
    return $ms.ToArray()
}

$client = $null; $stream = $null; $last = $null; $lastSend = [DateTime]::MinValue
while (-not $game.HasExited) {
    if (-not $client) {
        try {
            $client = New-Object System.Net.Sockets.TcpClient
            $client.NoDelay = $true
            $client.Connect("127.0.0.1", $Port)
            $stream = $client.GetStream()
            $last = $null
        } catch {
            $client = $null; Start-Sleep -Milliseconds 500; continue
        }
    }
    $pkt = Get-Packet
    $now = [DateTime]::UtcNow
    $changed = ($null -eq $last) -or -not [System.Linq.Enumerable]::SequenceEqual([byte[]]$pkt, [byte[]]$last)
    if ($changed -or ($now - $lastSend).TotalMilliseconds -gt 500) {
        try { $stream.Write($pkt, 0, $pkt.Length); $last = $pkt; $lastSend = $now }
        catch { $client.Close(); $client = $null }
    }
    Start-Sleep -Milliseconds 4
}
if ($client) { $client.Close() }
