"""The sanitized log export (UMVC3Hook/code/sanitize_log.cpp), built natively."""
import pathlib
import subprocess
import tempfile
import unittest

CODE = pathlib.Path(__file__).resolve().parents[1] / 'UMVC3Hook' / 'code'

class SanitizedLogTests(unittest.TestCase):
    def test_text_export(self):
        sample = r"""UMVC3Hook: Raw Command Line: "C:\Users\Player\game.exe" -secret
SteamLobby: room mode local SteamID 76561198000000000
SteamLobby: peer connected username="Other Guy" steamid=76561198000000001
LobbyFlow: launching match vs Other Guy as P1
LobbyRoom:   109775242892208269 "Player "the" lobby" 1/2 compatible=1 friend=0
Replay: recording game 2 as 2026-12-11_20-30-36_Player_vs_OtherGuy_P1
Spectate: feed source is now 76561198000000001
A line nobody listed: Other Guy beat Player, not Players
Input: controller "C:\Users\Player" 045E:02FF XInput
Input: controller "Bob's Pro Controller #2 (Bluetooth)" 057E:2009 DirectInput only
Environment: processor "AMD Ryzen 7 5800X 8-Core Processor             " signature=0x00A20F12 microcode=0x00000000/0x0A20120E logical cores=16 memory=32692 MB
Environment: 2 DLLs from outside Windows and the game (of 9 loaded): DINPUT8.dll, C:\Program Files (x86)\Steam\overlay.dll
D3D9Ex: d3d9.dll is not the system one (C:\Users\Player\Games (x86)\d3d9.dll)
D3D9Ex: adapter "AMD Radeon RX 6800" driver atidx9loader64.dll vendor=0x1002 device=0x73BF d3d9on12=0 d3d12=0 dxvk=0 driver_version=32.0.21001.9024
Updater: Wine install "/home/player/update.zip" -> "Z:\home\player" status=0
SteamLobby: published ping location iad=10+1,ord=11+1
SteamNet: (4) SteamNetworkingSockets lock held for 46.1ms.  (Performance warning.)  ServiceThread,BeginFetchNetworkConfig
[Netplay] Route: Relay (SDR) pop=ord | RTT: 31 ms | relay-est=32 ms
Primary router: ord#14 (192.0.2.1:27028)  Ping to relay = 23
Backup router: iad#470 ([2001:db8::1]:27028)  Ping = 10+-1=9 (front+back=total)
LobbyNative: prototype scheduler created at 0000000015264010
LobbyFlow: music started from aTitle::init (room)
FramePacing: the picture stood still for 992 ms: 990 ms before the frame began
  RSI=0x0000000015172B40 dti="uShotVulcanMysticStareBomb" vtable=0x0000000140AD8900
    +0x020: 9020F61400000000 0000803F00000000 2000000000000000 0000000000000000
  XMM04=0x0000000140D4C9980000000000000001
  C:\WINDOWS\System32\KERNEL32.DLL base=0x00007FF8D9AD0000 size=0xCB000 timestamp=0x99B7FFED version=6.2.26100.10248
  C:\Program Files (x86)\Steam\steamapps\common\ULTIMATE MARVEL VS. CAPCOM 3\Timestone.asi base=0x00007FFFF6930000 size=0xB6E000 timestamp=0x12CEA600 version=0.6.99.0
  C:\WINDOWS\System32\DriverStore\FileRepository\iigd_dch.inf_amd64_757104785c02f4c4\igc64.dll base=0x00007FF8C8080000 size=0x458D000 timestamp=0x63D086A2 version=31.0.101.4091
  E:\SteamLibrary\steamapps\common\ULTIMATE MARVEL VS. CAPCOM 3\d3d9.dll base=0x1
  D:\Johns Games\UMVC3\umvc3.exe base=0x0000000140000000 size=0xF06000
Environment: 1 DLLs: C:\Users\Bob Smith\AppData\Local\Medal\medal-hook64-v2.dll, B:\Program Files\Steam\tier0_s64.dll"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = pathlib.Path(tmp) / 'sanitize'
            subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-DSANITIZE_LOG_CLI',
                            str(CODE / 'sanitize_log.cpp'), '-o', str(exe)], check=True)
            lines = sample.splitlines()
            actual = subprocess.check_output([exe], input='\r\n'.join(lines), text=True).splitlines()
            self.assertEqual(actual, [
                'UMVC3Hook: Raw Command Line: <removed>',
                'SteamLobby: room mode local SteamID <id1>',
                'SteamLobby: peer connected username=<name> steamid=<id2>',
                'LobbyFlow: launching match vs <name> as P1',
                'LobbyRoom:   <id3> "<lobby>" 1/2 compatible=1 friend=0',
                'Replay: recording game 2 as <replay>',
                'Spectate: feed source is now <id2>',
                'A line nobody listed: <name> beat <name>, not Players',
                'Input: controller "<path>" 045E:02FF XInput',
                lines[9],
                lines[10],
                lines[11],
                'D3D9Ex: d3d9.dll is not the system one (<path>\\d3d9.dll)',
                lines[13],
                'Updater: Wine install "<path>/update.zip" -> "<path>" status=0',
                'SteamLobby: published ping location <removed>',
                lines[16], lines[17],
                'Primary router: ord#14 (<ip>)  Ping to relay = 23',
                'Backup router: iad#470 ([<ip>]:27028)  Ping = 10+-1=9 (front+back=total)',
                *lines[20:29],
                '  <path>\\steamapps\\common\\ULTIMATE MARVEL VS. CAPCOM 3\\d3d9.dll base=0x1',
                '  <path>\\umvc3.exe base=0x0000000140000000 size=0xF06000',
                'Environment: 1 DLLs: C:\\Users\\<user>\\AppData\\Local\\Medal\\medal-hook64-v2.dll, B:\\Program Files\\Steam\\tier0_s64.dll',
            ])
            # A line with a NUL in it, or longer than any the mod writes, is left out.
            odd = b'Replay: closed secret\0Player\n' + b'x' * 5000 + b'\nNetplay: delay changed to 2\n'
            self.assertEqual(subprocess.check_output([exe], input=odd), b'Netplay: delay changed to 2\n')
            self.assertNotEqual(subprocess.run([exe], input=b'', capture_output=True).returncode, 0)


if __name__ == '__main__':
    unittest.main()
