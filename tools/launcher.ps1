# KimiKiss: EbiKore+ PC Port - Setup & Play Launcher (Windows PowerShell 5.1 + WPF)
# Zero extra dependencies: uses built-in Windows WPF and .NET Framework.

param(
    [switch]$SelfTest
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName PresentationFramework
Add-Type -AssemblyName PresentationCore
Add-Type -AssemblyName WindowsBase
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.IO.Compression.FileSystem

# Inline C# helper for fast ISO9660 inspection, async process streaming, and background tasks
# without blocking the WPF Dispatcher thread.
$helperCode = @"
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Threading.Tasks;

public class KimiKissIsoInfo
{
    public bool ValidIso;
    public bool HasElf;
    public long ElfSize;
    public bool DetectedD027;
    public bool DetectedD041;
    public string Error;
}

public class KimiKissAsyncRunner
{
    public readonly ConcurrentQueue<string> Lines = new ConcurrentQueue<string>();
    private Process _proc;
    private readonly object _lock = new object();
    public volatile bool Running = false;
    public volatile int ExitCode = -1;
    public volatile string ActiveKind = "";

    public void Enqueue(string line)
    {
        if (line != null) Lines.Enqueue(line);
    }

    public bool StartProcess(string kind, string fileName, string arguments, string workingDir)
    {
        lock (_lock)
        {
            if (Running) return false;
            Running = true;
            ExitCode = -1;
            ActiveKind = kind;
            var psi = new ProcessStartInfo
            {
                FileName = fileName,
                Arguments = arguments,
                WorkingDirectory = workingDir,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };
            var p = new Process { StartInfo = psi, EnableRaisingEvents = true };
            p.OutputDataReceived += (s, e) => { if (e.Data != null) Lines.Enqueue(e.Data); };
            p.ErrorDataReceived  += (s, e) => { if (e.Data != null) Lines.Enqueue(e.Data); };
            p.Exited += (s, e) =>
            {
                try { p.WaitForExit(); ExitCode = p.ExitCode; } catch { ExitCode = -1; }
                Running = false;
            };
            _proc = p;
            p.Start();
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
            return true;
        }
    }

    public void Cancel()
    {
        lock (_lock)
        {
            try
            {
                if (_proc != null && !_proc.HasExited)
                {
                    Lines.Enqueue("[launcher] Cancelling process...");
                    _proc.Kill();
                }
            }
            catch { }
        }
    }

    public bool StartEnglishPatch(string jpIso, string outIso, string toolDir)
    {
        lock (_lock)
        {
            if (Running) return false;
            Running = true;
            ExitCode = -1;
            ActiveKind = "en_patch";
        }

        Task.Run(() =>
        {
            try
            {
                ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
                Directory.CreateDirectory(toolDir);

                Lines.Enqueue("[en-patch] Verifying Japanese ISO SHA-1 (this takes a few seconds)...");
                string sha1;
                using (var fs = File.OpenRead(jpIso))
                using (var alg = SHA1.Create())
                {
                    var hash = alg.ComputeHash(fs);
                    var sb = new StringBuilder(hash.Length * 2);
                    foreach (var b in hash) sb.Append(b.ToString("x2"));
                    sha1 = sb.ToString();
                }
                Lines.Enqueue("[en-patch] ISO SHA-1: " + sha1);
                if (!string.Equals(sha1, "40a70c43ef4c57b8bcdfeab3814437c3eaf4821c", StringComparison.OrdinalIgnoreCase))
                {
                    Lines.Enqueue("[en-patch] ERROR: SHA-1 does not match clean JP eb!Kore+ KimiKiss (SLPS-25850).");
                    Lines.Enqueue("[en-patch] Expected: 40a70c43ef4c57b8bcdfeab3814437c3eaf4821c");
                    ExitCode = 2;
                    Running = false;
                    return;
                }

                string xdeltaPatch = Path.Combine(toolDir, "KimiKiss_EN.xdelta");
                string xdeltaZip   = Path.Combine(toolDir, "xdelta3-3.1.0-x86_64.exe.zip");
                string xdeltaExe   = Path.Combine(toolDir, "xdelta3-3.1.0-x86_64.exe");

                using (var wc = new WebClient())
                {
                    wc.Headers.Add("User-Agent", "KimiKissRecomp-Launcher");
                    if (!File.Exists(xdeltaPatch) || new FileInfo(xdeltaPatch).Length == 0)
                    {
                        Lines.Enqueue("[en-patch] Downloading KimiKiss_EN.xdelta from BrokenMesh/KimiKiss_AI_Translation (MIT)...");
                        wc.DownloadFile("https://raw.githubusercontent.com/BrokenMesh/KimiKiss_AI_Translation/main/release/KimiKiss_EN.xdelta", xdeltaPatch);
                    }
                    else
                    {
                        Lines.Enqueue("[en-patch] Using cached KimiKiss_EN.xdelta.");
                    }

                    if (!File.Exists(xdeltaExe))
                    {
                        Lines.Enqueue("[en-patch] Downloading xdelta3 v3.1.0 from jmacd/xdelta-gpl (Apache-2.0)...");
                        wc.DownloadFile("https://github.com/jmacd/xdelta-gpl/releases/download/v3.1.0/xdelta3-3.1.0-x86_64.exe.zip", xdeltaZip);
                        ZipFile.ExtractToDirectory(xdeltaZip, toolDir);
                    }
                }

                if (!File.Exists(xdeltaExe))
                {
                    foreach (var f in Directory.GetFiles(toolDir, "*.exe")) { xdeltaExe = f; break; }
                }

                if (File.Exists(outIso)) File.Delete(outIso);
                Lines.Enqueue("[en-patch] Applying xdelta patch -> " + outIso + " ...");
                var psi = new ProcessStartInfo
                {
                    FileName = xdeltaExe,
                    Arguments = string.Format("-d -s \"{0}\" \"{1}\" \"{2}\"", jpIso, xdeltaPatch, outIso),
                    UseShellExecute = false,
                    CreateNoWindow = true,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true
                };
                using (var p = Process.Start(psi))
                {
                    string stdout = p.StandardOutput.ReadToEnd();
                    string stderr = p.StandardError.ReadToEnd();
                    p.WaitForExit();
                    if (!string.IsNullOrWhiteSpace(stdout)) Lines.Enqueue(stdout.Trim());
                    if (!string.IsNullOrWhiteSpace(stderr)) Lines.Enqueue(stderr.Trim());
                    ExitCode = p.ExitCode;
                }
                if (ExitCode == 0)
                    Lines.Enqueue("[en-patch] SUCCESS: Created " + outIso);
                else
                    Lines.Enqueue("[en-patch] FAILED with exit code " + ExitCode);
            }
            catch (Exception ex)
            {
                Lines.Enqueue("[en-patch] ERROR: " + ex.Message);
                ExitCode = 1;
            }
            finally
            {
                Running = false;
            }
        });
        return true;
    }

    public static KimiKissIsoInfo InspectIso(string isoPath, string extractElfPath)
    {
        var info = new KimiKissIsoInfo();
        try
        {
            if (string.IsNullOrEmpty(isoPath) || !File.Exists(isoPath))
            {
                info.Error = "File does not exist.";
                return info;
            }
            using (var fs = File.OpenRead(isoPath))
            {
                const int kSector = 2048;
                byte[] pvd = new byte[kSector];
                fs.Seek(16L * kSector, SeekOrigin.Begin);
                if (fs.Read(pvd, 0, kSector) != kSector || Encoding.ASCII.GetString(pvd, 1, 5) != "CD001")
                {
                    info.Error = "Not a valid ISO9660 image.";
                    return info;
                }
                info.ValidIso = true;
                uint rootLsn  = BitConverter.ToUInt32(pvd, 156 + 2);
                uint rootSize = Math.Min(BitConverter.ToUInt32(pvd, 156 + 10), 256u * 1024u);
                byte[] rootBuf = new byte[rootSize];
                fs.Seek((long)rootLsn * kSector, SeekOrigin.Begin);
                fs.Read(rootBuf, 0, (int)rootSize);

                int off = 0;
                while (off + 34 <= rootSize)
                {
                    int recLen = rootBuf[off];
                    if (recLen == 0)
                    {
                        off = ((off / kSector) + 1) * kSector;
                        continue;
                    }
                    if (recLen < 34 || off + recLen > rootSize) break;
                    int nameLen = rootBuf[off + 32];
                    if (nameLen > 0 && 33 + nameLen <= recLen)
                    {
                        string name = Encoding.ASCII.GetString(rootBuf, off + 33, nameLen).ToUpperInvariant();
                        int semi = name.IndexOf(';');
                        if (semi >= 0) name = name.Substring(0, semi);
                        if (name == "SLPS_258.50")
                        {
                            uint fileLsn  = BitConverter.ToUInt32(rootBuf, off + 2);
                            uint fileSize = BitConverter.ToUInt32(rootBuf, off + 10);
                            info.HasElf = true;
                            info.ElfSize = fileSize;

                            byte[] elf = new byte[fileSize];
                            fs.Seek((long)fileLsn * kSector, SeekOrigin.Begin);
                            int got = 0;
                            while (got < (int)fileSize)
                            {
                                int n = fs.Read(elf, got, (int)fileSize - got);
                                if (n <= 0) break;
                                got += n;
                            }

                            if (!string.IsNullOrEmpty(extractElfPath))
                            {
                                Directory.CreateDirectory(Path.GetDirectoryName(extractElfPath));
                                File.WriteAllBytes(extractElfPath, elf);
                            }

                            uint w1, w2;
                            if (ReadElfU32(elf, 0x0011604Cu, out w1) && w1 != 0x0C0588C9u) info.DetectedD027 = true;
                            if (ReadElfU32(elf, 0x0017DFD4u, out w2) && w2 == 0x24051410u) info.DetectedD041 = true;
                            return info;
                        }
                    }
                    off += recLen;
                }
                info.Error = "SLPS_258.50 not found in ISO root.";
            }
        }
        catch (Exception ex)
        {
            info.Error = ex.Message;
        }
        return info;
    }

    private static bool ReadElfU32(byte[] elf, uint vaddr, out uint value)
    {
        value = 0;
        if (elf.Length < 52 || elf[0] != 0x7F || elf[1] != (byte)'E' || elf[2] != (byte)'L' || elf[3] != (byte)'F')
            return false;
        uint phoff = BitConverter.ToUInt32(elf, 0x1C);
        ushort phentsize = BitConverter.ToUInt16(elf, 0x2A);
        ushort phnum = BitConverter.ToUInt16(elf, 0x2C);
        for (int i = 0; i < phnum; ++i)
        {
            int b = (int)phoff + i * phentsize;
            if (b + 32 > elf.Length) break;
            if (BitConverter.ToUInt32(elf, b) != 1u) continue;
            uint pOff = BitConverter.ToUInt32(elf, b + 4);
            uint pVaddr = BitConverter.ToUInt32(elf, b + 8);
            uint pFilesz = BitConverter.ToUInt32(elf, b + 16);
            if (vaddr >= pVaddr && (vaddr - pVaddr) + 4 <= pFilesz)
            {
                int fOff = (int)(pOff + (vaddr - pVaddr));
                if (fOff + 4 <= elf.Length)
                {
                    value = BitConverter.ToUInt32(elf, fOff);
                    return true;
                }
            }
        }
        return false;
    }

    private static bool FindIsoFile(FileStream fs, string pathUpper, out uint outLsn, out uint outSize)
    {
        outLsn = 0;
        outSize = 0;
        const int kSector = 2048;
        byte[] pvd = new byte[kSector];
        fs.Seek(16L * kSector, SeekOrigin.Begin);
        if (fs.Read(pvd, 0, kSector) != kSector || Encoding.ASCII.GetString(pvd, 1, 5) != "CD001")
            return false;

        uint curLsn = BitConverter.ToUInt32(pvd, 156 + 2);
        uint curSize = Math.Min(BitConverter.ToUInt32(pvd, 156 + 10), 256u * 1024u);
        string[] parts = pathUpper.Split(new[] { '/' }, StringSplitOptions.RemoveEmptyEntries);
        for (int pi = 0; pi < parts.Length; ++pi)
        {
            if (curLsn == 0 || curSize == 0) return false;
            byte[] dir = new byte[curSize];
            fs.Seek((long)curLsn * kSector, SeekOrigin.Begin);
            if (fs.Read(dir, 0, (int)curSize) != (int)curSize) return false;

            bool found = false;
            int off = 0;
            while (off + 34 <= (int)curSize)
            {
                int recLen = dir[off];
                if (recLen == 0)
                {
                    off = ((off / kSector) + 1) * kSector;
                    continue;
                }
                if (recLen < 34 || off + recLen > (int)curSize) break;
                int nameLen = dir[off + 32];
                if (nameLen > 0 && 33 + nameLen <= recLen)
                {
                    string name = Encoding.ASCII.GetString(dir, off + 33, nameLen).ToUpperInvariant();
                    int semi = name.IndexOf(';');
                    if (semi >= 0) name = name.Substring(0, semi);
                    if (name == parts[pi])
                    {
                        uint nextLsn = BitConverter.ToUInt32(dir, off + 2);
                        uint nextSize = BitConverter.ToUInt32(dir, off + 10);
                        if (pi == parts.Length - 1)
                        {
                            outLsn = nextLsn;
                            outSize = nextSize;
                            return nextSize > 0;
                        }
                        curLsn = nextLsn;
                        curSize = Math.Min(nextSize, 256u * 1024u);
                        found = true;
                        break;
                    }
                }
                off += recLen;
            }
            if (!found) return false;
        }
        return false;
    }

    // Extract 128x128 BGRA32 game icon from GRAPH/GRAPH0.ARC (mc_icon/kimikiss.ico) inside the user's ISO.
    public static byte[] ExtractIconBgraFromIso(string isoPath)
    {
        try
        {
            if (string.IsNullOrEmpty(isoPath) || !File.Exists(isoPath)) return null;
            byte[] arc;
            using (var fs = File.OpenRead(isoPath))
            {
                uint lsn, size;
                if (!FindIsoFile(fs, "GRAPH/GRAPH0.ARC", out lsn, out size) || size > 16u * 1024u * 1024u)
                    return null;
                arc = new byte[size];
                fs.Seek((long)lsn * 2048L, SeekOrigin.Begin);
                int got = 0;
                while (got < (int)size)
                {
                    int n = fs.Read(arc, got, (int)size - got);
                    if (n <= 0) break;
                    got += n;
                }
                if (got != (int)size) return null;
            }

            for (int off = 0; off + 20 <= arc.Length; off += 4)
            {
                if (BitConverter.ToUInt32(arc, off) != 0x00010000u) continue;
                uint anim = BitConverter.ToUInt32(arc, off + 4);
                uint ttype = BitConverter.ToUInt32(arc, off + 8);
                uint res = BitConverter.ToUInt32(arc, off + 12);
                uint nverts = BitConverter.ToUInt32(arc, off + 16);
                if (anim < 1 || anim > 32 || ttype > 15 || (ttype & 4) == 0 ||
                    res != 0x3F800000u || nverts < 3 || nverts > 10000)
                    continue;

                int p = off + 20 + (int)nverts * ((int)anim * 8 + 16);
                if (p + 20 > arc.Length) continue;
                uint nframes = BitConverter.ToUInt32(arc, p + 16);
                if (nframes > 256) continue;
                p += 20;
                bool okFrames = true;
                for (uint fr = 0; fr < nframes; ++fr)
                {
                    if (p + 8 > arc.Length) { okFrames = false; break; }
                    uint nkeys = BitConverter.ToUInt32(arc, p + 4);
                    if (nkeys > 1024) { okFrames = false; break; }
                    p += 8 + (int)nkeys * 8;
                }
                if (!okFrames || p > arc.Length) continue;

                ushort[] pixels = new ushort[128 * 128];
                int pixCount = 0;
                if ((ttype & 8) != 0)
                {
                    if (p + 4 > arc.Length) continue;
                    uint rleBytes = BitConverter.ToUInt32(arc, p);
                    p += 4;
                    if (rleBytes == 0 || rleBytes > 128u * 1024u || p + (int)rleBytes > arc.Length) continue;
                    int endP = p + (int)rleBytes;
                    while (p + 2 <= endP && pixCount < pixels.Length)
                    {
                        ushort code = BitConverter.ToUInt16(arc, p);
                        p += 2;
                        if (code < 0xFF00)
                        {
                            if (p + 2 > endP) break;
                            ushort val = BitConverter.ToUInt16(arc, p);
                            p += 2;
                            int count = Math.Min((int)code, pixels.Length - pixCount);
                            for (int i = 0; i < count; ++i) pixels[pixCount++] = val;
                        }
                        else
                        {
                            int run = 0x10000 - code;
                            for (int i = 0; i < run && p + 2 <= endP && pixCount < pixels.Length; ++i)
                            {
                                pixels[pixCount++] = BitConverter.ToUInt16(arc, p);
                                p += 2;
                            }
                        }
                    }
                }
                else
                {
                    if (p + 128 * 128 * 2 > arc.Length) continue;
                    for (int i = 0; i < pixels.Length; ++i)
                        pixels[pixCount++] = BitConverter.ToUInt16(arc, p + i * 2);
                }

                if (pixCount != 128 * 128) continue;

                byte[] bgra = new byte[128 * 128 * 4];
                for (int i = 0; i < 128 * 128; ++i)
                {
                    ushort val = pixels[i];
                    byte r = (byte)(((val >> 0) & 31) * 255 / 31);
                    byte g = (byte)(((val >> 5) & 31) * 255 / 31);
                    byte b = (byte)(((val >> 10) & 31) * 255 / 31);
                    bgra[i * 4 + 0] = b;
                    bgra[i * 4 + 1] = g;
                    bgra[i * 4 + 2] = r;
                    bgra[i * 4 + 3] = 255;
                }

                bool[] visited = new bool[128 * 128];
                var q = new Queue<int>(4096);
                Action<int> trySeed = idx =>
                {
                    if (!visited[idx] &&
                        bgra[idx * 4 + 0] == 255 &&
                        bgra[idx * 4 + 1] == 255 &&
                        bgra[idx * 4 + 2] == 255)
                    {
                        visited[idx] = true;
                        q.Enqueue(idx);
                    }
                };
                for (int x = 0; x < 128; ++x) trySeed(x);
                for (int y = 0; y < 128; ++y)
                {
                    trySeed(y * 128 + 0);
                    trySeed(y * 128 + 127);
                }
                while (q.Count > 0)
                {
                    int idx = q.Dequeue();
                    bgra[idx * 4 + 3] = 0;
                    int x = idx & 127;
                    int y = idx >> 7;
                    if (x > 0) trySeed(idx - 1);
                    if (x < 127) trySeed(idx + 1);
                    if (y > 0) trySeed(idx - 128);
                    if (y < 127) trySeed(idx + 128);
                }
                return bgra;
            }
        }
        catch { }
        return null;
    }
}
"@

Add-Type -TypeDefinition $helperCode -ReferencedAssemblies @("System.IO.Compression.FileSystem")

$Inv = [System.Globalization.CultureInfo]::InvariantCulture
$RepoRoot   = Split-Path -Parent $PSScriptRoot
$ReleaseDir = Join-Path $RepoRoot "out\build\third_party\PS2Recomp\ps2xRuntime\Release"
$RunnerExe  = Join-Path $ReleaseDir "ps2EntryRunner.exe"
$IniPath    = Join-Path $ReleaseDir "kimikiss.ini"
$LocalDir   = Join-Path $RepoRoot ".local"
$CachedElf  = Join-Path $LocalDir "SLPS_258.50"
$CachedIcon = Join-Path $RepoRoot "out\launcher_cache\kimikiss_icon.png"
$BuildPs1   = Join-Path $RepoRoot "tools\build.ps1"
$PatchTools = Join-Path $RepoRoot "out\patch_tools"

# ---- INI Config Helpers (matches ps2_host_config.cpp 1:1) ----
function New-DefaultConfig {
    return [ordered]@{
        width              = 960
        height             = 720
        fullscreen         = $false
        fullscreen_mode    = "borderless"
        aspect             = "4:3"
        crop_bias          = 0.85
        internal_scale     = 1
        filter             = "bilinear"
        anime4k            = "off"
        scanlines          = 0.00
        vsync              = $true
        volume             = 1.00
        mute               = $false
        mute_unfocused     = $false
        swap_ab            = $false
        stick_to_dpad      = $false
        deadzone           = 0.35
        trigger_threshold  = 0.25
        rumble             = $true
        rumble_strength    = 1.00
        gamepad_index      = -1
        ignore_unfocused   = $true
        mouse_enabled      = $false
        iso_path           = ""
        save_dir           = ""
        mod_dir            = ""
        en_compat          = "auto"
        separate_mod_saves = $true
    }
}

function Parse-IniBool([string]$v, [bool]$fb) {
    switch ($v.Trim().ToLowerInvariant()) {
        "1"     { return $true }
        "true"  { return $true }
        "yes"   { return $true }
        "on"    { return $true }
        "0"     { return $false }
        "false" { return $false }
        "no"    { return $false }
        "off"   { return $false }
        default { return $fb }
    }
}

function Load-HostConfig([string]$path) {
    $cfg = New-DefaultConfig
    if (-not (Test-Path -LiteralPath $path)) { return $cfg }
    $sec = ""
    foreach ($raw in (Get-Content -LiteralPath $path -ErrorAction SilentlyContinue)) {
        $line = $raw.Trim()
        if ($line -eq "" -or $line.StartsWith("#") -or $line.StartsWith(";")) { continue }
        if ($line.StartsWith("[") -and $line.EndsWith("]")) {
            $sec = $line.Substring(1, $line.Length - 2).Trim().ToLowerInvariant()
            continue
        }
        $eq = $line.IndexOf('=')
        if ($eq -lt 0) { continue }
        $k = $line.Substring(0, $eq).Trim().ToLowerInvariant()
        $v = $line.Substring($eq + 1).Trim()
        $d = 0.0
        $n = 0
        if ($sec -eq "display") {
            if ($k -eq "width" -and [int]::TryParse($v, [ref]$n)) { $cfg.width = $n }
            elseif ($k -eq "height" -and [int]::TryParse($v, [ref]$n)) { $cfg.height = $n }
            elseif ($k -eq "fullscreen") { $cfg.fullscreen = Parse-IniBool $v $cfg.fullscreen }
            elseif ($k -eq "fullscreen_mode") { $cfg.fullscreen_mode = $v.ToLowerInvariant() }
            elseif ($k -eq "aspect") { $cfg.aspect = $v.ToLowerInvariant() }
            elseif ($k -eq "crop_bias" -and [double]::TryParse($v, [System.Globalization.NumberStyles]::Float, $Inv, [ref]$d)) { $cfg.crop_bias = [Math]::Max(0.0, [Math]::Min(1.0, $d)) }
            elseif ($k -eq "internal_scale" -and [int]::TryParse($v, [ref]$n)) { $cfg.internal_scale = [Math]::Max(1, [Math]::Min(8, $n)) }
            elseif ($k -eq "filter") { $cfg.filter = $v.ToLowerInvariant() }
            elseif ($k -eq "anime4k") { $cfg.anime4k = $v.ToLowerInvariant() }
            elseif ($k -eq "scanlines" -and [double]::TryParse($v, [System.Globalization.NumberStyles]::Float, $Inv, [ref]$d)) { $cfg.scanlines = [Math]::Max(0.0, [Math]::Min(1.0, $d)) }
            elseif ($k -eq "vsync") { $cfg.vsync = Parse-IniBool $v $cfg.vsync }
        } elseif ($sec -eq "audio") {
            if ($k -eq "volume" -and [double]::TryParse($v, [System.Globalization.NumberStyles]::Float, $Inv, [ref]$d)) { $cfg.volume = [Math]::Max(0.0, [Math]::Min(1.0, $d)) }
            elseif ($k -eq "mute") { $cfg.mute = Parse-IniBool $v $cfg.mute }
            elseif ($k -eq "mute_unfocused") { $cfg.mute_unfocused = Parse-IniBool $v $cfg.mute_unfocused }
        } elseif ($sec -eq "controller") {
            if ($k -eq "swap_ab") { $cfg.swap_ab = Parse-IniBool $v $cfg.swap_ab }
            elseif ($k -eq "stick_to_dpad") { $cfg.stick_to_dpad = Parse-IniBool $v $cfg.stick_to_dpad }
            elseif ($k -eq "deadzone" -and [double]::TryParse($v, [System.Globalization.NumberStyles]::Float, $Inv, [ref]$d)) { $cfg.deadzone = [Math]::Max(0.05, [Math]::Min(0.80, $d)) }
            elseif ($k -eq "trigger_threshold" -and [double]::TryParse($v, [System.Globalization.NumberStyles]::Float, $Inv, [ref]$d)) { $cfg.trigger_threshold = [Math]::Max(0.05, [Math]::Min(0.95, $d)) }
            elseif ($k -eq "rumble") { $cfg.rumble = Parse-IniBool $v $cfg.rumble }
            elseif ($k -eq "rumble_strength" -and [double]::TryParse($v, [System.Globalization.NumberStyles]::Float, $Inv, [ref]$d)) { $cfg.rumble_strength = [Math]::Max(0.0, [Math]::Min(1.0, $d)) }
            elseif ($k -eq "gamepad_index" -and [int]::TryParse($v, [ref]$n)) { $cfg.gamepad_index = [Math]::Max(-1, [Math]::Min(15, $n)) }
            elseif ($k -eq "ignore_unfocused") { $cfg.ignore_unfocused = Parse-IniBool $v $cfg.ignore_unfocused }
        } elseif ($sec -eq "mouse") {
            if ($k -eq "enabled") { $cfg.mouse_enabled = Parse-IniBool $v $cfg.mouse_enabled }
        } elseif ($sec -eq "paths") {
            if ($k -eq "iso_path") { $cfg.iso_path = $v }
            elseif ($k -eq "save_dir") { $cfg.save_dir = $v }
        } elseif ($sec -eq "mods") {
            if ($k -eq "mod_dir") { $cfg.mod_dir = $v }
            elseif ($k -eq "en_compat") { $cfg.en_compat = $v.ToLowerInvariant() }
            elseif ($k -eq "separate_mod_saves") { $cfg.separate_mod_saves = Parse-IniBool $v $cfg.separate_mod_saves }
        }
    }
    return $cfg
}

function Save-HostConfig([string]$path, $cfg) {
    $dir = Split-Path -Parent $path
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    $b = { param([bool]$x) if ($x) { "true" } else { "false" } }
    $f = { param([double]$x) $x.ToString("0.00", $Inv) }

    $lines = @(
        "# KimiKiss: EbiKore+ PC Port Settings"
        ""
        "[display]"
        "width = $($cfg.width)"
        "height = $($cfg.height)"
        "fullscreen = $(& $b $cfg.fullscreen)"
        "fullscreen_mode = $($cfg.fullscreen_mode)"
        "aspect = $($cfg.aspect)"
        "crop_bias = $(& $f $cfg.crop_bias)"
        "internal_scale = $($cfg.internal_scale)"
        "filter = $($cfg.filter)"
        "anime4k = $($cfg.anime4k)"
        "scanlines = $(& $f $cfg.scanlines)"
        "vsync = $(& $b $cfg.vsync)"
        ""
        "[audio]"
        "volume = $(& $f $cfg.volume)"
        "mute = $(& $b $cfg.mute)"
        "mute_unfocused = $(& $b $cfg.mute_unfocused)"
        ""
        "[controller]"
        "swap_ab = $(& $b $cfg.swap_ab)"
        "stick_to_dpad = $(& $b $cfg.stick_to_dpad)"
        "deadzone = $(& $f $cfg.deadzone)"
        "trigger_threshold = $(& $f $cfg.trigger_threshold)"
        "rumble = $(& $b $cfg.rumble)"
        "rumble_strength = $(& $f $cfg.rumble_strength)"
        "gamepad_index = $($cfg.gamepad_index)"
        "ignore_unfocused = $(& $b $cfg.ignore_unfocused)"
        ""
        "[mouse]"
        "enabled = $(& $b $cfg.mouse_enabled)"
        ""
        "[paths]"
        "iso_path = $($cfg.iso_path)"
        "save_dir = $($cfg.save_dir)"
        ""
        "[mods]"
        "mod_dir = $($cfg.mod_dir)"
        "en_compat = $($cfg.en_compat)"
        "separate_mod_saves = $(& $b $cfg.separate_mod_saves)"
    )
    [System.IO.File]::WriteAllLines($path, $lines, [System.Text.Encoding]::UTF8)
}

function Detect-Prerequisites {
    $vsFound = $false
    $vsDetail = "Not found"
    $cmakeFound = $false
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $json = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json 2>$null
        if ($json) {
            try {
                $parsed = $json | ConvertFrom-Json
                if ($parsed -and $parsed.Count -gt 0) {
                    $vsFound = $true
                    $vsPath = $parsed[0].installationPath
                    $vsName = $parsed[0].displayName
                    $vsDetail = "$vsName ($($parsed[0].installationVersion))"
                    if (Test-Path -LiteralPath (Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe")) {
                        $cmakeFound = $true
                    }
                }
            } catch {}
        }
    }
    if (-not $cmakeFound -and (Get-Command cmake.exe -ErrorAction SilentlyContinue)) { $cmakeFound = $true }

    $vkFound = $false
    $vkDetail = "VULKAN_SDK not set"
    $vkSdk = $env:VULKAN_SDK
    if (-not $vkSdk) {
        $vkSdk = [Environment]::GetEnvironmentVariable("VULKAN_SDK", "Machine")
        if (-not $vkSdk) { $vkSdk = [Environment]::GetEnvironmentVariable("VULKAN_SDK", "User") }
        if ($vkSdk) { $env:VULKAN_SDK = $vkSdk }
    }
    if ($vkSdk -and (Test-Path -LiteralPath (Join-Path $vkSdk "Bin\glslangValidator.exe"))) {
        $vkFound = $true
        $vkDetail = $vkSdk
    }

    return @{
        VsFound     = ($vsFound -and $cmakeFound)
        VsDetail    = if ($vsFound -and $cmakeFound) { $vsDetail } elseif ($vsFound) { "$vsDetail (CMake missing!)" } else { "Install Visual Studio / Build Tools ('Desktop development with C++')" }
        VkFound     = $vkFound
        VkDetail    = $vkDetail
        RunnerBuilt = (Test-Path -LiteralPath $RunnerExe)
    }
}

# ---- WPF XAML ----
[xml]$xaml = @"
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Title="KimiKiss: EbiKore+ PC Port Launcher"
        Width="860" Height="680" MinWidth="760" MinHeight="580"
        WindowStartupLocation="CenterScreen"
        Background="#16181D" Foreground="#E6EAF0" FontFamily="Segoe UI" FontSize="13">
  <Window.Resources>
    <Style TargetType="Button">
      <Setter Property="Background" Value="#2A303C"/>
      <Setter Property="Foreground" Value="#F0F4FA"/>
      <Setter Property="BorderBrush" Value="#3D4657"/>
      <Setter Property="BorderThickness" Value="1"/>
      <Setter Property="Padding" Value="12,6"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="Button">
            <Border Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}"
                    BorderThickness="{TemplateBinding BorderThickness}" CornerRadius="5" Padding="{TemplateBinding Padding}">
              <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/>
            </Border>
            <ControlTemplate.Triggers>
              <Trigger Property="IsMouseOver" Value="True">
                <Setter Property="Background" Value="#363E4E"/>
              </Trigger>
              <Trigger Property="IsEnabled" Value="False">
                <Setter Property="Opacity" Value="0.45"/>
              </Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>
    <Style TargetType="TextBox">
      <Setter Property="Background" Value="#1E222B"/>
      <Setter Property="Foreground" Value="#E6EAF0"/>
      <Setter Property="BorderBrush" Value="#3A4252"/>
      <Setter Property="Padding" Value="6,4"/>
      <Setter Property="CaretBrush" Value="#E6EAF0"/>
    </Style>
    <Style TargetType="ComboBox">
      <Setter Property="Background" Value="#1E222B"/>
      <Setter Property="Foreground" Value="#16181D"/>
      <Setter Property="Padding" Value="6,4"/>
    </Style>
    <Style TargetType="CheckBox">
      <Setter Property="Foreground" Value="#E6EAF0"/>
      <Setter Property="Margin" Value="0,4,0,4"/>
    </Style>
    <Style TargetType="GroupBox">
      <Setter Property="BorderBrush" Value="#2E3543"/>
      <Setter Property="Foreground" Value="#8AB4F8"/>
      <Setter Property="Margin" Value="0,0,0,10"/>
      <Setter Property="Padding" Value="10"/>
    </Style>
    <Style TargetType="ScrollBar">
      <Setter Property="Width" Value="9"/>
      <Setter Property="MinWidth" Value="9"/>
      <Setter Property="Background" Value="#16181D"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="ScrollBar">
            <Grid x:Name="GridRoot" Width="9" Background="{TemplateBinding Background}">
              <Track x:Name="PART_Track" IsDirectionReversed="True" Focusable="False">
                <Track.Thumb>
                  <Thumb Margin="1,2,1,2">
                    <Thumb.Template>
                      <ControlTemplate TargetType="Thumb">
                        <Border x:Name="ThumbBorder" CornerRadius="4" Background="#363E4E"/>
                        <ControlTemplate.Triggers>
                          <Trigger Property="IsMouseOver" Value="True">
                            <Setter TargetName="ThumbBorder" Property="Background" Value="#4E5970"/>
                          </Trigger>
                          <Trigger Property="IsDragging" Value="True">
                            <Setter TargetName="ThumbBorder" Property="Background" Value="#697896"/>
                          </Trigger>
                        </ControlTemplate.Triggers>
                      </ControlTemplate>
                    </Thumb.Template>
                  </Thumb>
                </Track.Thumb>
              </Track>
            </Grid>
            <ControlTemplate.Triggers>
              <Trigger Property="Orientation" Value="Horizontal">
                <Setter TargetName="GridRoot" Property="Height" Value="9"/>
                <Setter TargetName="GridRoot" Property="Width" Value="Auto"/>
                <Setter TargetName="PART_Track" Property="IsDirectionReversed" Value="False"/>
              </Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>
    <Style TargetType="TabItem">
      <Setter Property="Foreground" Value="#B8C1CE"/>
      <Setter Property="Background" Value="#1E222B"/>
      <Setter Property="BorderBrush" Value="#2E3543"/>
      <Setter Property="Padding" Value="12,6"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="TabItem">
            <Border x:Name="Bd" Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}"
                    BorderThickness="1,1,1,0" CornerRadius="5,5,0,0" Padding="{TemplateBinding Padding}" Margin="0,0,3,0">
              <ContentPresenter ContentSource="Header" HorizontalAlignment="Center" VerticalAlignment="Center"/>
            </Border>
            <ControlTemplate.Triggers>
              <Trigger Property="IsSelected" Value="True">
                <Setter TargetName="Bd" Property="Background" Value="#2B3240"/>
                <Setter TargetName="Bd" Property="BorderBrush" Value="#4A566E"/>
                <Setter Property="Foreground" Value="#FFFFFF"/>
                <Setter Property="FontWeight" Value="SemiBold"/>
              </Trigger>
              <Trigger Property="IsMouseOver" Value="True">
                <Setter TargetName="Bd" Property="Background" Value="#262C38"/>
              </Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>
  </Window.Resources>

  <Grid Margin="14">
    <Grid.RowDefinitions>
      <RowDefinition Height="Auto"/>
      <RowDefinition Height="*"/>
      <RowDefinition Height="Auto"/>
    </Grid.RowDefinitions>

    <!-- Header -->
    <DockPanel Grid.Row="0" Margin="0,0,0,10" LastChildFill="False">
      <Image x:Name="ImgHeaderIcon" DockPanel.Dock="Left" Width="44" Height="44" Margin="0,0,12,0"
             VerticalAlignment="Center" RenderOptions.BitmapScalingMode="HighQuality"/>
      <StackPanel DockPanel.Dock="Left" VerticalAlignment="Center">
        <TextBlock Text="KimiKiss: EbiKore+  —  Native PC Port" FontSize="20" FontWeight="SemiBold" Foreground="#F6C1CE"/>
        <TextBlock Text="Vulkan GS Renderer  •  60 FPS  •  Xbox / DualShock / Keyboard  •  Optional English Patch Support"
                   FontSize="12" Foreground="#9AA4B2" Margin="0,2,0,0"/>
      </StackPanel>
      <Button x:Name="BtnRefresh" Content="Refresh Checks" DockPanel.Dock="Right" VerticalAlignment="Center"/>
    </DockPanel>

    <!-- Tabs -->
    <TabControl x:Name="MainTabs" Grid.Row="1" Background="#1C1F26" BorderBrush="#2E3543">

      <!-- TAB 1: Home & Setup -->
      <TabItem Header="  Home &amp; Setup  ">
        <ScrollViewer VerticalScrollBarVisibility="Auto" Padding="12">
          <StackPanel>
            <GroupBox Header="1. Prerequisites &amp; Build Status">
              <Grid>
                <Grid.ColumnDefinitions>
                  <ColumnDefinition Width="26"/>
                  <ColumnDefinition Width="190"/>
                  <ColumnDefinition Width="*"/>
                  <ColumnDefinition Width="Auto"/>
                </Grid.ColumnDefinitions>
                <Grid.RowDefinitions>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                </Grid.RowDefinitions>

                <TextBlock x:Name="IconVs" Grid.Row="0" Grid.Column="0" Text="•" FontWeight="Bold" VerticalAlignment="Center"/>
                <TextBlock Grid.Row="0" Grid.Column="1" Text="C++ Build Tools + CMake" VerticalAlignment="Center" FontWeight="SemiBold"/>
                <TextBlock x:Name="TxtVs" Grid.Row="0" Grid.Column="2" Text="Checking..." Foreground="#B8C1CE" TextWrapping="Wrap" VerticalAlignment="Center" Margin="6,4"/>
                <Button x:Name="BtnDownloadVs" Grid.Row="0" Grid.Column="3" Content="Get VS Build Tools" Margin="6,3,0,3"/>

                <TextBlock x:Name="IconVk" Grid.Row="1" Grid.Column="0" Text="•" FontWeight="Bold" VerticalAlignment="Center"/>
                <TextBlock Grid.Row="1" Grid.Column="1" Text="Vulkan SDK (1.4.x)" VerticalAlignment="Center" FontWeight="SemiBold"/>
                <TextBlock x:Name="TxtVk" Grid.Row="1" Grid.Column="2" Text="Checking..." Foreground="#B8C1CE" TextWrapping="Wrap" VerticalAlignment="Center" Margin="6,4"/>
                <Button x:Name="BtnDownloadVk" Grid.Row="1" Grid.Column="3" Content="Get Vulkan SDK" Margin="6,3,0,3"/>

                <TextBlock x:Name="IconIso" Grid.Row="2" Grid.Column="0" Text="•" FontWeight="Bold" VerticalAlignment="Center"/>
                <TextBlock Grid.Row="2" Grid.Column="1" Text="Game ISO (SLPS-25850)" VerticalAlignment="Center" FontWeight="SemiBold"/>
                <TextBlock x:Name="TxtIsoStatus" Grid.Row="2" Grid.Column="2" Text="No ISO selected" Foreground="#B8C1CE" TextWrapping="Wrap" VerticalAlignment="Center" Margin="6,4"/>
                <Button x:Name="BtnBrowseIsoHome" Grid.Row="2" Grid.Column="3" Content="Select ISO..." Margin="6,3,0,3"/>

                <TextBlock x:Name="IconBuild" Grid.Row="3" Grid.Column="0" Text="•" FontWeight="Bold" VerticalAlignment="Center"/>
                <TextBlock Grid.Row="3" Grid.Column="1" Text="Compiled Executable" VerticalAlignment="Center" FontWeight="SemiBold"/>
                <TextBlock x:Name="TxtBuildStatus" Grid.Row="3" Grid.Column="2" Text="Checking..." Foreground="#B8C1CE" TextWrapping="Wrap" VerticalAlignment="Center" Margin="6,4"/>
                <TextBlock Grid.Row="3" Grid.Column="3" Text="(Release x64)" Foreground="#7D8796" VerticalAlignment="Center" Margin="8,3,4,3"/>
              </Grid>
            </GroupBox>

            <GroupBox Header="2. Your Game ISO Path">
              <StackPanel>
                <TextBlock Text="Select your own Japanese KimiKiss: EbiKore+ ISO (SLPS-25850) or a pre-patched KimiKiss_EN.iso:"
                           Foreground="#B8C1CE" Margin="0,0,0,6" TextWrapping="Wrap"/>
                <DockPanel>
                  <Button x:Name="BtnBrowseIso2" Content="Browse..." DockPanel.Dock="Right" Margin="8,0,0,0"/>
                  <TextBox x:Name="TxtIsoPathHome"/>
                </DockPanel>
                <TextBlock x:Name="TxtIsoBadge" Text="" Margin="0,6,0,0" Foreground="#7FD6A0" FontWeight="SemiBold"/>
              </StackPanel>
            </GroupBox>

            <GroupBox Header="3. Optional: Unofficial English Translation Patch">
              <StackPanel>
                <TextBlock TextWrapping="Wrap" Foreground="#C8D0DC" Margin="0,0,0,8">
                  Supports the unofficial English translation by BrokenMesh/KimiKiss_AI_Translation (MIT License).
                  You can select an already patched KimiKiss_EN.iso above, place loose mod files in a mods folder,
                  or click below to automatically patch a copy of your clean Japanese ISO (your original ISO is never modified).
                </TextBlock>
                <WrapPanel>
                  <Button x:Name="BtnApplyEnPatch" Content="Apply English Patch to Selected JP ISO" Background="#2B4B3F" BorderBrush="#417561" Margin="0,0,8,4"/>
                  <Button x:Name="BtnOpenEnRepo" Content="BrokenMesh GitHub (Credits &amp; Info)" Margin="0,0,8,4"/>
                  <Button x:Name="BtnOpenModsDir" Content="Open Mods Folder" Margin="0,0,0,4"/>
                </WrapPanel>
              </StackPanel>
            </GroupBox>

            <Border Background="#20242E" BorderBrush="#31394A" BorderThickness="1" CornerRadius="6" Padding="10">
              <TextBlock TextWrapping="Wrap" Foreground="#9FA9B8" FontSize="12">
                First-time setup: 1) Install Visual Studio Build Tools ('Desktop development with C++') &amp; Vulkan SDK if marked missing.
                2) Select your KimiKiss ISO. 3) Click 'Build Game' (downloads dependencies and compiles once, ~5-10 min).
                4) Click 'Play KimiKiss' — press F2 anytime in-game to tweak settings live.
              </TextBlock>
            </Border>
          </StackPanel>
        </ScrollViewer>
      </TabItem>

      <!-- TAB 2: Settings (Synced with kimikiss.ini / F2) -->
      <TabItem Header="  Settings (Synced with F2)  ">
        <ScrollViewer VerticalScrollBarVisibility="Auto" Padding="12">
          <StackPanel>
            <GroupBox Header="Display">
              <Grid>
                <Grid.ColumnDefinitions>
                  <ColumnDefinition Width="175"/>
                  <ColumnDefinition Width="*"/>
                  <ColumnDefinition Width="165"/>
                  <ColumnDefinition Width="*"/>
                </Grid.ColumnDefinitions>
                <Grid.RowDefinitions>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                </Grid.RowDefinitions>

                <TextBlock Grid.Row="0" Grid.Column="0" Text="Window Resolution:" VerticalAlignment="Center" Margin="0,4"/>
                <ComboBox x:Name="CmbResolution" Grid.Row="0" Grid.Column="1" Margin="4,4,14,4">
                  <ComboBoxItem Content="960x720 (4:3 Default)" Tag="960x720"/>
                  <ComboBoxItem Content="1280x720 (720p)" Tag="1280x720"/>
                  <ComboBoxItem Content="1920x1080 (1080p)" Tag="1920x1080"/>
                  <ComboBoxItem Content="2560x1440 (1440p)" Tag="2560x1440"/>
                  <ComboBoxItem Content="3840x2160 (4K)" Tag="3840x2160"/>
                </ComboBox>

                <TextBlock Grid.Row="0" Grid.Column="2" Text="Window Mode:" VerticalAlignment="Center" Margin="0,4"/>
                <ComboBox x:Name="CmbFullscreen" Grid.Row="0" Grid.Column="3" Margin="4,4,0,4">
                  <ComboBoxItem Content="Windowed" Tag="windowed"/>
                  <ComboBoxItem Content="Borderless Fullscreen" Tag="borderless"/>
                  <ComboBoxItem Content="Exclusive Fullscreen" Tag="exclusive"/>
                </ComboBox>

                <TextBlock Grid.Row="1" Grid.Column="0" Text="Aspect Ratio:" VerticalAlignment="Center" Margin="0,4"/>
                <ComboBox x:Name="CmbAspect" Grid.Row="1" Grid.Column="1" Margin="4,4,14,4">
                  <ComboBoxItem Content="4:3 DAR (Authentic)" Tag="4:3"/>
                  <ComboBoxItem Content="Integer Pixel Scale" Tag="integer"/>
                  <ComboBoxItem Content="16:9 Crop (Zoom-to-Fill)" Tag="16:9-crop"/>
                  <ComboBoxItem Content="16:9 Stretch" Tag="16:9-stretch"/>
                </ComboBox>

                <TextBlock Grid.Row="1" Grid.Column="2" Text="Internal GS Scale:" VerticalAlignment="Center" Margin="0,4"/>
                <ComboBox x:Name="CmbScale" Grid.Row="1" Grid.Column="3" Margin="4,4,0,4">
                  <ComboBoxItem Content="1x (Native PS2)" Tag="1"/>
                  <ComboBoxItem Content="2x (High Res)" Tag="2"/>
                  <ComboBoxItem Content="3x (1440p+)" Tag="3"/>
                  <ComboBoxItem Content="4x (4K Internal)" Tag="4"/>
                  <ComboBoxItem Content="6x (Ultra)" Tag="6"/>
                  <ComboBoxItem Content="8x (Max 8192px)" Tag="8"/>
                </ComboBox>

                <TextBlock Grid.Row="2" Grid.Column="0" Text="Scaling Filter:" VerticalAlignment="Center" Margin="0,4"/>
                <ComboBox x:Name="CmbFilter" Grid.Row="2" Grid.Column="1" Margin="4,4,14,4">
                  <ComboBoxItem Content="Nearest (Crisp Pixels)" Tag="nearest"/>
                  <ComboBoxItem Content="Bilinear (Smooth)" Tag="bilinear"/>
                  <ComboBoxItem Content="Sharp-Bilinear" Tag="sharp-bilinear"/>
                  <ComboBoxItem Content="Bicubic (Mitchell)" Tag="bicubic"/>
                </ComboBox>

                <CheckBox x:Name="ChkVsync" Grid.Row="2" Grid.Column="2" Grid.ColumnSpan="2" Content="VSync (Recommended)" VerticalAlignment="Center" Margin="4,4,0,4"/>

                <TextBlock x:Name="LblCropBias" Grid.Row="3" Grid.Column="0" Text="16:9 Crop Bias (0.85):" VerticalAlignment="Center" Margin="0,4"/>
                <Slider x:Name="SldCropBias" Grid.Row="3" Grid.Column="1" Minimum="0" Maximum="1" TickFrequency="0.05" IsSnapToTickEnabled="True" VerticalAlignment="Center" Margin="4,4,14,4"/>

                <TextBlock x:Name="LblScanlines" Grid.Row="3" Grid.Column="2" Text="Scanlines (0%):" VerticalAlignment="Center" Margin="0,4"/>
                <Slider x:Name="SldScanlines" Grid.Row="3" Grid.Column="3" Minimum="0" Maximum="1" TickFrequency="0.05" IsSnapToTickEnabled="True" VerticalAlignment="Center" Margin="4,4,0,4"/>

                <TextBlock Grid.Row="4" Grid.Column="0" Text="Anime4K CNN (2x):" VerticalAlignment="Center" Margin="0,4"/>
                <ComboBox x:Name="CmbAnime4K" Grid.Row="4" Grid.Column="1" Grid.ColumnSpan="3" Margin="4,4,0,4">
                  <ComboBoxItem Content="Off (Authentic PS2)" Tag="off"/>
                  <ComboBoxItem Content="Characters Only (2x CNN on Sprites, Text Untouched)" Tag="characters"/>
                  <ComboBoxItem Content="Full Frame (2x CNN on Whole 640x448 Frame)" Tag="full-frame"/>
                </ComboBox>
              </Grid>
            </GroupBox>

            <GroupBox Header="Audio">
              <Grid>
                <Grid.ColumnDefinitions>
                  <ColumnDefinition Width="175"/>
                  <ColumnDefinition Width="*"/>
                  <ColumnDefinition Width="Auto"/>
                </Grid.ColumnDefinitions>
                <Grid.RowDefinitions>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                </Grid.RowDefinitions>
                <TextBlock x:Name="LblVolume" Grid.Row="0" Grid.Column="0" Text="Master Volume (100%):" VerticalAlignment="Center" Margin="0,4"/>
                <Slider x:Name="SldVolume" Grid.Row="0" Grid.Column="1" Minimum="0" Maximum="1" TickFrequency="0.05" IsSnapToTickEnabled="True" VerticalAlignment="Center" Margin="4,4,14,4"/>
                <CheckBox x:Name="ChkMute" Grid.Row="0" Grid.Column="2" Content="Mute Audio" VerticalAlignment="Center"/>
                <CheckBox x:Name="ChkMuteUnfocused" Grid.Row="1" Grid.Column="0" Grid.ColumnSpan="3" Content="Mute Audio When Window Unfocused"/>
              </Grid>
            </GroupBox>

            <GroupBox Header="Controller &amp; Mouse">
              <Grid>
                <Grid.ColumnDefinitions>
                  <ColumnDefinition Width="*"/>
                  <ColumnDefinition Width="*"/>
                </Grid.ColumnDefinitions>
                <Grid.RowDefinitions>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="Auto"/>
                </Grid.RowDefinitions>

                <CheckBox x:Name="ChkIgnoreUnfocused" Grid.Row="0" Grid.Column="0" Content="Ignore Input When Window Unfocused"/>
                <CheckBox x:Name="ChkSwapAB" Grid.Row="0" Grid.Column="1" Content="Swap Xbox A/B (A = Confirm, B = Cancel)"/>
                <CheckBox x:Name="ChkStickDpad" Grid.Row="1" Grid.Column="0" Content="Left Stick Emulates D-Pad in Menus"/>
                <CheckBox x:Name="ChkMouse" Grid.Row="1" Grid.Column="1" Content="Enable Mouse Controls (VN QoL)"/>
                <CheckBox x:Name="ChkRumble" Grid.Row="2" Grid.Column="0" Content="Enable Controller Vibration (XInput)"/>

                <DockPanel Grid.Row="2" Grid.Column="1" Margin="0,2">
                  <TextBlock Text="Gamepad Slot:" VerticalAlignment="Center" Margin="0,0,8,0"/>
                  <ComboBox x:Name="CmbGamepadSlot" Width="130" HorizontalAlignment="Left">
                    <ComboBoxItem Content="Auto (First)" Tag="-1"/>
                    <ComboBoxItem Content="Slot 0" Tag="0"/>
                    <ComboBoxItem Content="Slot 1" Tag="1"/>
                    <ComboBoxItem Content="Slot 2" Tag="2"/>
                    <ComboBoxItem Content="Slot 3" Tag="3"/>
                  </ComboBox>
                </DockPanel>

                <StackPanel Grid.Row="3" Grid.Column="0" Margin="0,4,16,0">
                  <TextBlock x:Name="LblDeadzone" Text="Stick Deadzone (0.35):"/>
                  <Slider x:Name="SldDeadzone" Minimum="0.05" Maximum="0.80" TickFrequency="0.05" IsSnapToTickEnabled="True"/>
                </StackPanel>
                <StackPanel Grid.Row="3" Grid.Column="1" Margin="0,4,0,0">
                  <TextBlock x:Name="LblTrigger" Text="LT/RT Trigger Threshold (0.25):"/>
                  <Slider x:Name="SldTrigger" Minimum="0.05" Maximum="0.95" TickFrequency="0.05" IsSnapToTickEnabled="True"/>
                </StackPanel>
                <StackPanel Grid.Row="4" Grid.Column="0" Margin="0,4,16,0">
                  <TextBlock x:Name="LblRumbleStr" Text="Rumble Strength (100%):"/>
                  <Slider x:Name="SldRumbleStr" Minimum="0" Maximum="1" TickFrequency="0.05" IsSnapToTickEnabled="True"/>
                </StackPanel>
              </Grid>
            </GroupBox>

            <GroupBox Header="Paths &amp; Mods">
              <StackPanel>
                <TextBlock Text="Custom Save Directory (mc0 — leave blank for default .local\mc0):" Foreground="#B8C1CE"/>
                <DockPanel Margin="0,3,0,8">
                  <Button x:Name="BtnOpenSaveDir" Content="Open" DockPanel.Dock="Right" Margin="6,0,0,0"/>
                  <Button x:Name="BtnBrowseSaveDir" Content="Browse..." DockPanel.Dock="Right" Margin="6,0,0,0"/>
                  <TextBox x:Name="TxtSaveDir"/>
                </DockPanel>

                <TextBlock Text="Mod Directory (loose files overriding ISO — leave blank for default mods\):" Foreground="#B8C1CE"/>
                <DockPanel Margin="0,3,0,8">
                  <Button x:Name="BtnBrowseModDir" Content="Browse..." DockPanel.Dock="Right" Margin="6,0,0,0"/>
                  <TextBox x:Name="TxtModDir"/>
                </DockPanel>

                <DockPanel Margin="0,2,0,4">
                  <TextBlock Text="EN Patch Hooks:" VerticalAlignment="Center" Margin="0,0,10,0"/>
                  <ComboBox x:Name="CmbEnCompat" Width="260" HorizontalAlignment="Left">
                    <ComboBoxItem Content="Auto (Detect Patched ISO / Mod)" Tag="auto"/>
                    <ComboBoxItem Content="Always On (D-027 + D-041)" Tag="on"/>
                    <ComboBoxItem Content="Off (Original JP Code Only)" Tag="off"/>
                  </ComboBox>
                </DockPanel>
                <CheckBox x:Name="ChkSepModSaves" Content="Separate Save Folder for Modded / English Play (mc0_mod)"
                          ToolTip="Recommended: sharing a save folder where the JP version created System Data first will keep some saved text (like default Topic Bag names) in Japanese."/>
                <TextBlock Text="Note: Sharing a save folder initialized by the JP ISO keeps some System Data text (e.g. Topic Bag names) in Japanese."
                           Foreground="#9AA4B2" FontSize="11" TextWrapping="Wrap" Margin="20,0,0,4"/>
              </StackPanel>
            </GroupBox>

            <StackPanel Orientation="Horizontal" Margin="0,4,0,0">
              <Button x:Name="BtnSaveSettings" Content="Save Settings to kimikiss.ini" Background="#29466E" BorderBrush="#3F6BA8" Margin="0,0,8,0"/>
              <Button x:Name="BtnResetDefaults" Content="Reset Defaults"/>
            </StackPanel>
          </StackPanel>
        </ScrollViewer>
      </TabItem>

      <!-- TAB 3: Build Log & Controls -->
      <TabItem Header="  Build Log &amp; Controls  ">
        <Grid Margin="10">
          <Grid.RowDefinitions>
            <RowDefinition Height="Auto"/>
            <RowDefinition Height="*"/>
            <RowDefinition Height="Auto"/>
          </Grid.RowDefinitions>
          <DockPanel Grid.Row="0" Margin="0,0,0,6">
            <TextBlock Text="Build / Patch Output Log" FontWeight="SemiBold" Foreground="#8AB4F8" VerticalAlignment="Center"/>
            <StackPanel Orientation="Horizontal" DockPanel.Dock="Right" HorizontalAlignment="Right">
              <Button x:Name="BtnCancelTask" Content="Cancel Task" IsEnabled="False" Background="#6E2929" BorderBrush="#A83F3F" Margin="0,0,6,0"/>
              <Button x:Name="BtnClearLog" Content="Clear Log"/>
            </StackPanel>
          </DockPanel>
          <TextBox x:Name="TxtLog" Grid.Row="1" IsReadOnly="True" VerticalScrollBarVisibility="Auto" HorizontalScrollBarVisibility="Auto"
                   FontFamily="Consolas" FontSize="12" Background="#101217" Foreground="#D4DCE8" TextWrapping="NoWrap"/>
          <GroupBox Grid.Row="2" Header="In-Game Controls &amp; Hotkeys" Margin="0,8,0,0">
            <TextBlock TextWrapping="Wrap" FontSize="12" Foreground="#C4CCD8">
              Hotkeys:  F2 / Alt+O = PC Settings  |  F9 = Cycle Scaling Filter  |  F10 = Cycle Aspect Ratio  |  F11 / Alt+Enter = Fullscreen  |  F1 = Dev Debugger&#x0a;
              Keyboard:  Arrows/WASD = D-Pad  |  Z/Enter = Circle (Confirm)  |  X/Esc/Backspace = Cross (Cancel)  |  C/V = Square/Triangle  |  Q/E = L1/R1  |  Space/Tab = Start/Select&#x0a;
              Credits:  PS2Recomp (GPL-3.0)  •  gothamor/gta-vcs-recomp SPU2 (GPL-3.0)  •  BrokenMesh/KimiKiss_AI_Translation (MIT)  •  xdelta3 (Apache-2.0)
            </TextBlock>
          </GroupBox>
        </Grid>
      </TabItem>
    </TabControl>

    <!-- Bottom Action Bar -->
    <DockPanel Grid.Row="2" Margin="0,12,0,0">
      <StackPanel Orientation="Horizontal" DockPanel.Dock="Right">
        <Button x:Name="BtnBuild" Content="Build Game" Padding="18,9" FontWeight="SemiBold" Margin="0,0,10,0"
                Background="#2D4A6E" BorderBrush="#4672A8"/>
        <Button x:Name="BtnPlay" Content="Play KimiKiss" Padding="24,9" FontSize="14" FontWeight="Bold"
                Background="#A63B5B" BorderBrush="#D95F84"/>
      </StackPanel>
      <TextBlock x:Name="TxtStatus" Text="Ready." VerticalAlignment="Center" Foreground="#B8C1CE" TextTrimming="CharacterEllipsis" Margin="2,0,12,0"/>
    </DockPanel>
  </Grid>
</Window>
"@

$reader = New-Object System.Xml.XmlNodeReader $xaml
$window = [Windows.Markup.XamlReader]::Load($reader)

# Grab named controls (supports x:Name namespace prefix)
$controls = @{}
$xaml.SelectNodes("//*[@*[local-name()='Name']]") | ForEach-Object {
    $attr = $_.Attributes | Where-Object { $_.LocalName -eq "Name" } | Select-Object -First 1
    if ($attr -and $attr.Value) {
        $controls[$attr.Value] = $window.FindName($attr.Value)
    }
}

$runner = New-Object KimiKissAsyncRunner
$script:currentConfig = Load-HostConfig $IniPath
$script:isoInfo = $null
$script:pendingPatchedIso = ""
$script:iconSourceIso = ""

function New-FallbackLauncherIcon {
    try {
        $dv = New-Object System.Windows.Media.DrawingVisual
        $dc = $dv.RenderOpen()
        $c1 = [System.Windows.Media.Color]::FromRgb(235, 92, 132)
        $c2 = [System.Windows.Media.Color]::FromRgb(166, 59, 91)
        $bgBrush = New-Object System.Windows.Media.LinearGradientBrush -ArgumentList @($c1, $c2, 45.0)
        $pen = New-Object System.Windows.Media.Pen -ArgumentList @([System.Windows.Media.Brushes]::White, 3.0)
        $rect = New-Object System.Windows.Rect -ArgumentList @(6.0, 6.0, 116.0, 116.0)
        $dc.DrawRoundedRectangle($bgBrush, $pen, $rect, 26.0, 26.0)
        $ff = New-Object System.Windows.Media.FontFamily -ArgumentList @("Segoe UI")
        $tf = New-Object System.Windows.Media.Typeface -ArgumentList @(
            $ff,
            [System.Windows.FontStyles]::Normal,
            [System.Windows.FontWeights]::Bold,
            [System.Windows.FontStretches]::Normal)
        $ft = New-Object System.Windows.Media.FormattedText -ArgumentList @(
            "K", $Inv, [System.Windows.FlowDirection]::LeftToRight, $tf, 74.0, [System.Windows.Media.Brushes]::White)
        $px = (128.0 - $ft.Width) / 2.0
        $py = (128.0 - $ft.Height) / 2.0 - 2.0
        $pt = New-Object System.Windows.Point -ArgumentList @($px, $py)
        $dc.DrawText($ft, $pt)
        $dc.Close()
        $rtb = New-Object System.Windows.Media.Imaging.RenderTargetBitmap -ArgumentList @(
            128, 128, 96, 96, [System.Windows.Media.PixelFormats]::Pbgra32)
        $rtb.Render($dv)
        $rtb.Freeze()
        return $rtb
    } catch {
        return $null
    }
}

function Update-LauncherIcon([string]$isoPath) {
    $bmp = $null
    try {
        if ($isoPath -and (Test-Path -LiteralPath $isoPath) -and (($script:iconSourceIso -ne $isoPath) -or (-not (Test-Path -LiteralPath $CachedIcon)))) {
            $bgra = [KimiKissAsyncRunner]::ExtractIconBgraFromIso($isoPath)
            if ($bgra -and $bgra.Length -eq (128 * 128 * 4)) {
                $bmp = [System.Windows.Media.Imaging.BitmapSource]::Create(
                    128, 128, 96, 96, [System.Windows.Media.PixelFormats]::Bgra32, $null, $bgra, 128 * 4)
                $bmp.Freeze()
                $script:iconSourceIso = $isoPath
                try {
                    $cacheDir = Split-Path -Parent $CachedIcon
                    if (-not (Test-Path -LiteralPath $cacheDir)) { New-Item -ItemType Directory -Path $cacheDir -Force | Out-Null }
                    $enc = New-Object System.Windows.Media.Imaging.PngBitmapEncoder
                    $enc.Frames.Add([System.Windows.Media.Imaging.BitmapFrame]::Create($bmp))
                    $fs = [System.IO.File]::Create($CachedIcon)
                    try { $enc.Save($fs) } finally { $fs.Dispose() }
                } catch {}
            }
        }
        if (-not $bmp -and (Test-Path -LiteralPath $CachedIcon)) {
            $bi = New-Object System.Windows.Media.Imaging.BitmapImage
            $bi.BeginInit()
            $bi.CacheOption = [System.Windows.Media.Imaging.BitmapCacheOption]::OnLoad
            $bi.UriSource = New-Object System.Uri($CachedIcon, [System.UriKind]::Absolute)
            $bi.EndInit()
            $bi.Freeze()
            $bmp = $bi
        }
    } catch {}
    if (-not $bmp) {
        $bmp = New-FallbackLauncherIcon
    }
    if ($bmp) {
        $window.Icon = $bmp
        if ($controls.ImgHeaderIcon) { $controls.ImgHeaderIcon.Source = $bmp }
    }
}

function Append-Log([string]$msg) {
    $controls.TxtLog.AppendText("$msg`r`n")
    $controls.TxtLog.ScrollToEnd()
}

function Select-ComboByTag($cmb, [string]$tag) {
    for ($i = 0; $i -lt $cmb.Items.Count; $i++) {
        if ([string]$cmb.Items[$i].Tag -eq $tag) {
            $cmb.SelectedIndex = $i
            return
        }
    }
    $cmb.SelectedIndex = 0
}

function Get-ComboTag($cmb, [string]$fallback) {
    if ($cmb.SelectedItem -and $cmb.SelectedItem.Tag) { return [string]$cmb.SelectedItem.Tag }
    return $fallback
}

function Sync-ConfigToUi($cfg) {
    $controls.TxtIsoPathHome.Text = $cfg.iso_path
    $controls.TxtSaveDir.Text = $cfg.save_dir
    $controls.TxtModDir.Text = $cfg.mod_dir

    $resTag = "$($cfg.width)x$($cfg.height)"
    Select-ComboByTag $controls.CmbResolution $resTag
    $fsTag = if (-not $cfg.fullscreen) { "windowed" } else { $cfg.fullscreen_mode }
    Select-ComboByTag $controls.CmbFullscreen $fsTag
    Select-ComboByTag $controls.CmbAspect $cfg.aspect
    Select-ComboByTag $controls.CmbScale ([string]$cfg.internal_scale)
    Select-ComboByTag $controls.CmbFilter $cfg.filter
    Select-ComboByTag $controls.CmbAnime4K $cfg.anime4k
    $controls.ChkVsync.IsChecked = $cfg.vsync
    $controls.SldCropBias.Value = $cfg.crop_bias
    $controls.SldScanlines.Value = $cfg.scanlines

    $controls.SldVolume.Value = $cfg.volume
    $controls.ChkMute.IsChecked = $cfg.mute
    $controls.ChkMuteUnfocused.IsChecked = $cfg.mute_unfocused

    $controls.ChkIgnoreUnfocused.IsChecked = $cfg.ignore_unfocused
    $controls.ChkSwapAB.IsChecked = $cfg.swap_ab
    $controls.ChkStickDpad.IsChecked = $cfg.stick_to_dpad
    $controls.ChkMouse.IsChecked = $cfg.mouse_enabled
    $controls.ChkRumble.IsChecked = $cfg.rumble
    Select-ComboByTag $controls.CmbGamepadSlot ([string]$cfg.gamepad_index)
    $controls.SldDeadzone.Value = $cfg.deadzone
    $controls.SldTrigger.Value = $cfg.trigger_threshold
    $controls.SldRumbleStr.Value = $cfg.rumble_strength

    Select-ComboByTag $controls.CmbEnCompat $cfg.en_compat
    $controls.ChkSepModSaves.IsChecked = $cfg.separate_mod_saves
    Update-SliderLabels
}

function Read-ConfigFromUi {
    $cfg = New-DefaultConfig
    $resParts = (Get-ComboTag $controls.CmbResolution "960x720").Split('x')
    $cfg.width = [int]$resParts[0]
    $cfg.height = [int]$resParts[1]
    $fsTag = Get-ComboTag $controls.CmbFullscreen "windowed"
    if ($fsTag -eq "windowed") { $cfg.fullscreen = $false; $cfg.fullscreen_mode = "borderless" }
    else { $cfg.fullscreen = $true; $cfg.fullscreen_mode = $fsTag }

    $cfg.aspect = Get-ComboTag $controls.CmbAspect "4:3"
    $cfg.internal_scale = [int](Get-ComboTag $controls.CmbScale "1")
    $cfg.filter = Get-ComboTag $controls.CmbFilter "bilinear"
    $cfg.anime4k = Get-ComboTag $controls.CmbAnime4K "off"
    $cfg.vsync = [bool]$controls.ChkVsync.IsChecked
    $cfg.crop_bias = [double]$controls.SldCropBias.Value
    $cfg.scanlines = [double]$controls.SldScanlines.Value

    $cfg.volume = [double]$controls.SldVolume.Value
    $cfg.mute = [bool]$controls.ChkMute.IsChecked
    $cfg.mute_unfocused = [bool]$controls.ChkMuteUnfocused.IsChecked

    $cfg.ignore_unfocused = [bool]$controls.ChkIgnoreUnfocused.IsChecked
    $cfg.swap_ab = [bool]$controls.ChkSwapAB.IsChecked
    $cfg.stick_to_dpad = [bool]$controls.ChkStickDpad.IsChecked
    $cfg.mouse_enabled = [bool]$controls.ChkMouse.IsChecked
    $cfg.rumble = [bool]$controls.ChkRumble.IsChecked
    $cfg.gamepad_index = [int](Get-ComboTag $controls.CmbGamepadSlot "-1")
    $cfg.deadzone = [double]$controls.SldDeadzone.Value
    $cfg.trigger_threshold = [double]$controls.SldTrigger.Value
    $cfg.rumble_strength = [double]$controls.SldRumbleStr.Value

    $cfg.iso_path = $controls.TxtIsoPathHome.Text.Trim()
    $cfg.save_dir = $controls.TxtSaveDir.Text.Trim()
    $cfg.mod_dir = $controls.TxtModDir.Text.Trim()
    $cfg.en_compat = Get-ComboTag $controls.CmbEnCompat "auto"
    $cfg.separate_mod_saves = [bool]$controls.ChkSepModSaves.IsChecked
    return $cfg
}

function Update-SliderLabels {
    $controls.LblCropBias.Text  = "16:9 Crop Bias (" + $controls.SldCropBias.Value.ToString("0.00", $Inv) + "):"
    $controls.LblScanlines.Text = "Scanlines (" + [int][Math]::Round($controls.SldScanlines.Value * 100) + "%):"
    $controls.LblVolume.Text    = "Master Volume (" + [int][Math]::Round($controls.SldVolume.Value * 100) + "%):"
    $controls.LblDeadzone.Text  = "Stick Deadzone (" + $controls.SldDeadzone.Value.ToString("0.00", $Inv) + "):"
    $controls.LblTrigger.Text   = "LT/RT Trigger Threshold (" + $controls.SldTrigger.Value.ToString("0.00", $Inv) + "):"
    $controls.LblRumbleStr.Text = "Rumble Strength (" + [int][Math]::Round($controls.SldRumbleStr.Value * 100) + "%):"
}

function Set-Indicator($iconCtrl, [bool]$ok) {
    if ($ok) {
        $iconCtrl.Text = "OK"
        $iconCtrl.Foreground = [Windows.Media.Brushes]::LightGreen
    } else {
        $iconCtrl.Text = "!!"
        $iconCtrl.Foreground = [Windows.Media.Brushes]::Salmon
    }
}

function Refresh-AllStatus {
    $pre = Detect-Prerequisites
    Set-Indicator $controls.IconVs $pre.VsFound
    $controls.TxtVs.Text = $pre.VsDetail
    Set-Indicator $controls.IconVk $pre.VkFound
    $controls.TxtVk.Text = $pre.VkDetail

    $isoPath = $controls.TxtIsoPathHome.Text.Trim()
    $isoValid = $false
    if ($isoPath -ne "" -and (Test-Path -LiteralPath $isoPath)) {
        $script:isoInfo = [KimiKissAsyncRunner]::InspectIso($isoPath, "")
        if ($script:isoInfo.ValidIso -and $script:isoInfo.HasElf) {
            $isoValid = $true
            if ($script:isoInfo.DetectedD027 -or $script:isoInfo.DetectedD041) {
                $controls.TxtIsoStatus.Text = "Valid KimiKiss ISO (English Patch Detected)"
                $controls.TxtIsoBadge.Text = "Detected: English-patched KimiKiss ISO (D-027/D-041 auto-hooks ready)"
                $controls.TxtIsoBadge.Foreground = [Windows.Media.Brushes]::LightSkyBlue
            } else {
                $controls.TxtIsoStatus.Text = "Valid Japanese KimiKiss ISO (SLPS-25850)"
                $controls.TxtIsoBadge.Text = "Detected: Original Japanese KimiKiss: EbiKore+ ISO (SLPS-25850)"
                $controls.TxtIsoBadge.Foreground = [Windows.Media.Brushes]::LightGreen
            }
        } else {
            $controls.TxtIsoStatus.Text = "Invalid ISO: $($script:isoInfo.Error)"
            $controls.TxtIsoBadge.Text = "Warning: $($script:isoInfo.Error)"
            $controls.TxtIsoBadge.Foreground = [Windows.Media.Brushes]::Salmon
        }
    } else {
        $script:isoInfo = $null
        $controls.TxtIsoStatus.Text = "Select your KimiKiss: EbiKore+ (SLPS-25850) ISO"
        $controls.TxtIsoBadge.Text = ""
    }
    Set-Indicator $controls.IconIso $isoValid

    Set-Indicator $controls.IconBuild $pre.RunnerBuilt
    if ($pre.RunnerBuilt) {
        $controls.TxtBuildStatus.Text = "Ready: out\build\...\Release\ps2EntryRunner.exe"
        $controls.BtnBuild.Content = "Rebuild Game"
    } else {
        $controls.TxtBuildStatus.Text = "Not built yet — click 'Build Game' below"
        $controls.BtnBuild.Content = "Build Game"
    }

    $busy = $runner.Running
    $controls.BtnBuild.IsEnabled = (-not $busy) -and $pre.VsFound -and $pre.VkFound -and $isoValid
    $controls.BtnPlay.IsEnabled  = (-not $busy) -and $pre.RunnerBuilt -and $isoValid
    $controls.BtnApplyEnPatch.IsEnabled = (-not $busy) -and $isoValid -and (-not ($script:isoInfo.DetectedD027))
    $controls.BtnCancelTask.IsEnabled = $busy

    Update-LauncherIcon ($isoPath)
}

function Browse-IsoFile {
    $dlg = New-Object System.Windows.Forms.OpenFileDialog
    $dlg.Title = "Select KimiKiss: EbiKore+ ISO (SLPS-25850)"
    $dlg.Filter = "PS2 Disc Image (*.iso)|*.iso|All Files (*.*)|*.*"
    if ($controls.TxtIsoPathHome.Text -and (Test-Path -LiteralPath (Split-Path -Parent $controls.TxtIsoPathHome.Text))) {
        $dlg.InitialDirectory = Split-Path -Parent $controls.TxtIsoPathHome.Text
    }
    if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
        $controls.TxtIsoPathHome.Text = $dlg.FileName
        Refresh-AllStatus
    }
}

function Browse-Folder([string]$title, $targetBox) {
    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.Description = $title
    if ($targetBox.Text -and (Test-Path -LiteralPath $targetBox.Text)) { $dlg.SelectedPath = $targetBox.Text }
    if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
        $targetBox.Text = $dlg.SelectedPath
    }
}

# Wire slider events
foreach ($s in @($controls.SldCropBias, $controls.SldScanlines, $controls.SldVolume, $controls.SldDeadzone, $controls.SldTrigger, $controls.SldRumbleStr)) {
    $s.Add_ValueChanged({ Update-SliderLabels })
}

# Wire buttons
$controls.BtnRefresh.Add_Click({ Refresh-AllStatus; $controls.TxtStatus.Text = "Status refreshed." })
$controls.BtnBrowseIsoHome.Add_Click({ Browse-IsoFile })
$controls.BtnBrowseIso2.Add_Click({ Browse-IsoFile })
$controls.TxtIsoPathHome.Add_LostFocus({ Refresh-AllStatus })

$controls.BtnDownloadVs.Add_Click({ Start-Process "https://visualstudio.microsoft.com/visual-cpp-build-tools/" })
$controls.BtnDownloadVk.Add_Click({ Start-Process "https://vulkan.lunarg.com/sdk/home#windows" })
$controls.BtnOpenEnRepo.Add_Click({ Start-Process "https://github.com/BrokenMesh/KimiKiss_AI_Translation" })

$controls.BtnOpenModsDir.Add_Click({
    $d = $controls.TxtModDir.Text.Trim()
    if ($d -eq "") { $d = Join-Path $ReleaseDir "mods" }
    if (-not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
    Start-Process explorer.exe "`"$d`""
})

$controls.BtnBrowseSaveDir.Add_Click({ Browse-Folder "Select Save Directory (mc0)" $controls.TxtSaveDir })
$controls.BtnBrowseModDir.Add_Click({ Browse-Folder "Select Loose Mod Directory" $controls.TxtModDir })
$controls.BtnOpenSaveDir.Add_Click({
    $d = $controls.TxtSaveDir.Text.Trim()
    if ($d -eq "") { $d = Join-Path $LocalDir "mc0" }
    if (-not (Test-Path -LiteralPath $d)) { New-Item -ItemType Directory -Path $d -Force | Out-Null }
    Start-Process explorer.exe "`"$d`""
})

$controls.BtnSaveSettings.Add_Click({
    $cfg = Read-ConfigFromUi
    Save-HostConfig $IniPath $cfg
    $controls.TxtStatus.Text = "Settings saved to kimikiss.ini."
    Refresh-AllStatus
})

$controls.BtnResetDefaults.Add_Click({
    $curIso = $controls.TxtIsoPathHome.Text.Trim()
    $def = New-DefaultConfig
    $def.iso_path = $curIso
    Sync-ConfigToUi $def
    $controls.TxtStatus.Text = "Defaults restored (click Save Settings to persist)."
})

$controls.BtnClearLog.Add_Click({ $controls.TxtLog.Clear() })
$controls.BtnCancelTask.Add_Click({ $runner.Cancel() })

$controls.BtnBuild.Add_Click({
    $cfg = Read-ConfigFromUi
    Save-HostConfig $IniPath $cfg
    $iso = $cfg.iso_path
    if (-not $iso -or -not (Test-Path -LiteralPath $iso)) {
        [System.Windows.MessageBox]::Show("Please select a valid KimiKiss ISO first.", "KimiKiss Launcher", "OK", "Warning") | Out-Null
        return
    }
    $genReady = Test-Path -LiteralPath (Join-Path $RepoRoot "generated\ee\register_functions.cpp")
    $isPatchedIso = ($script:isoInfo -ne $null) -and ($script:isoInfo.DetectedD027 -or $script:isoInfo.DetectedD041)
    if ((-not $genReady) -and $isPatchedIso) {
        [System.Windows.MessageBox]::Show(
            "For the first-time build, please select your original Japanese KimiKiss: EbiKore+ ISO (SLPS-25850) so ps2_recomp generates clean C++ code.`r`n`r`nOnce built, switch back to KimiKiss_EN.iso (or click 'Apply English Patch') to play in English!",
            "Use Original Japanese ISO for First Build", "OK", "Information") | Out-Null
        return
    }
    $controls.MainTabs.SelectedIndex = 2
    Append-Log "=== Starting Release build ==="
    if ($genReady -and $isPatchedIso) {
        Append-Log "[launcher] Using existing generated/ee/ (skipping re-recomp of English-patched ELF)."
        $args = "-NoProfile -ExecutionPolicy Bypass -File `"$BuildPs1`" -Config Release"
    } else {
        Append-Log "[launcher] ISO: $iso"
        $args = "-NoProfile -ExecutionPolicy Bypass -File `"$BuildPs1`" -Config Release -Iso `"$iso`""
    }
    if ($runner.StartProcess("build", "powershell.exe", $args, $RepoRoot)) {
        $controls.TxtStatus.Text = "Building KimiKiss (Release)... see Build Log tab."
        Refresh-AllStatus
    }
})

$controls.BtnApplyEnPatch.Add_Click({
    $jpIso = $controls.TxtIsoPathHome.Text.Trim()
    if (-not $jpIso -or -not (Test-Path -LiteralPath $jpIso)) { return }
    $outIso = Join-Path (Split-Path -Parent $jpIso) "KimiKiss_EN.iso"
    $ans = [System.Windows.MessageBox]::Show(
        "This will verify your clean JP ISO, download KimiKiss_EN.xdelta (BrokenMesh/KimiKiss_AI_Translation, MIT) and xdelta3 (Apache-2.0), and create:`r`n`r`n$outIso`r`n`r`nYour original JP ISO will NOT be modified. Continue?",
        "Apply Unofficial English Patch", "YesNo", "Question")
    if ($ans -ne [System.Windows.MessageBoxResult]::Yes) { return }

    $script:pendingPatchedIso = $outIso
    $controls.MainTabs.SelectedIndex = 2
    Append-Log "=== Starting Unofficial English Patch ==="
    if ($runner.StartEnglishPatch($jpIso, $outIso, $PatchTools)) {
        $controls.TxtStatus.Text = "Applying English patch... see Build Log tab."
        Refresh-AllStatus
    }
})

$controls.BtnPlay.Add_Click({
    $cfg = Read-ConfigFromUi
    if (-not $cfg.iso_path -or -not (Test-Path -LiteralPath $cfg.iso_path)) {
        [System.Windows.MessageBox]::Show("Please select a valid KimiKiss ISO first.", "KimiKiss Launcher", "OK", "Warning") | Out-Null
        return
    }
    if (-not (Test-Path -LiteralPath $RunnerExe)) {
        [System.Windows.MessageBox]::Show("Game executable is not built yet. Click 'Build Game' first.", "KimiKiss Launcher", "OK", "Warning") | Out-Null
        return
    }
    Save-HostConfig $IniPath $cfg

    # Ensure SLPS_258.50 is extracted in .local/ so saves stay safe across out/ rebuilds
    $controls.TxtStatus.Text = "Preparing SLPS_258.50 and launching..."
    $info = [KimiKissAsyncRunner]::InspectIso($cfg.iso_path, $CachedElf)
    if (-not $info.HasElf -or -not (Test-Path -LiteralPath $CachedElf)) {
        [System.Windows.MessageBox]::Show("Failed to extract SLPS_258.50 from the selected ISO: $($info.Error)", "Launch Error", "OK", "Error") | Out-Null
        return
    }

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $RunnerExe
    $psi.Arguments = "`"$CachedElf`""
    $psi.WorkingDirectory = $ReleaseDir
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    [void][System.Diagnostics.Process]::Start($psi)
    $window.Close()
})

# Poll background task output on WPF Dispatcher timer (100 ms)
$script:wasRunning = $false
$timer = New-Object System.Windows.Threading.DispatcherTimer
$timer.Interval = [TimeSpan]::FromMilliseconds(100)
$timer.Add_Tick({
    $line = ""
    $batch = 0
    while ($batch -lt 40 -and $runner.Lines.TryDequeue([ref]$line)) {
        Append-Log $line
        $batch++
    }
    if ($script:wasRunning -and (-not $runner.Running)) {
        $script:wasRunning = $false
        $kind = $runner.ActiveKind
        $rc = $runner.ExitCode
        if ($kind -eq "build") {
            if ($rc -eq 0) {
                Append-Log "=== BUILD SUCCEEDED! Click 'Play KimiKiss' to launch. ==="
                $controls.TxtStatus.Text = "Build succeeded! Click 'Play KimiKiss' to launch."
                $controls.MainTabs.SelectedIndex = 0
            } else {
                Append-Log "=== BUILD FAILED (exit code $rc) ==="
                $controls.TxtStatus.Text = "Build failed (exit code $rc). Check Build Log."
            }
        } elseif ($kind -eq "en_patch") {
            if ($rc -eq 0 -and (Test-Path -LiteralPath $script:pendingPatchedIso)) {
                $controls.TxtIsoPathHome.Text = $script:pendingPatchedIso
                $cfg = Read-ConfigFromUi
                Save-HostConfig $IniPath $cfg
                Append-Log "=== Switched Active ISO to $($script:pendingPatchedIso) ==="
                $controls.TxtStatus.Text = "English ISO created and selected! Click 'Play KimiKiss'."
                $controls.MainTabs.SelectedIndex = 0
            } else {
                $controls.TxtStatus.Text = "English patch failed (exit code $rc). Check Build Log."
            }
        }
        Refresh-AllStatus
    } elseif ($runner.Running) {
        $script:wasRunning = $true
    }
})
$timer.Start()

$window.Add_Closing({
    $timer.Stop()
    if ($runner.Running) { $runner.Cancel() }
})

# Initialize UI from kimikiss.ini
try {
    Sync-ConfigToUi $script:currentConfig
    Refresh-AllStatus

    if ($SelfTest) {
        $pre = Detect-Prerequisites
        Write-Output "SELFTEST_OK: VS=$($pre.VsFound) ($($pre.VsDetail)) | VK=$($pre.VkFound) ($($pre.VkDetail)) | Runner=$($pre.RunnerBuilt) | Icon=$($window.Icon -ne $null) | Ini=$IniPath"
        $timer.Stop()
        exit 0
    }

    [void]$window.ShowDialog()
} catch {
    if ($SelfTest) {
        Write-Error $_
        exit 1
    }
    [System.Windows.MessageBox]::Show(
        "KimiKiss Launcher encountered an unexpected error:`r`n`r`n$_`r`n`r`n$($_.ScriptStackTrace)",
        "KimiKiss Launcher Error", "OK", "Error") | Out-Null
    exit 1
}
