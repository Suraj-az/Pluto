// Packs the payload of PlutoSetup (format: see ParsePayload in src\setup\setup_engine.cpp). Compiled by build-setup.ps1 (C# 5).
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading.Tasks;

public static class PlutoPayload {
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool CreateCompressor(uint alg, IntPtr r, out IntPtr h);
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool SetCompressorInformation(IntPtr h, int c, ref uint v, IntPtr n);
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool Compress(IntPtr h, byte[] i, IntPtr n, byte[] o, IntPtr on, out IntPtr w);
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool CloseCompressor(IntPtr h);

    [DllImport("cabinet.dll", SetLastError = true)] static extern bool CreateDecompressor(uint alg, IntPtr r, out IntPtr h);
    [DllImport("cabinet.dll", SetLastError = true)] static extern bool Decompress(IntPtr h, byte[] input, IntPtr n, byte[] output, IntPtr size, out IntPtr written);
    [DllImport("cabinet.dll")] static extern bool CloseDecompressor(IntPtr h);

    static bool MatchesInput(byte[] compressed, byte[] original) {
        IntPtr h, written;
        if (!CreateDecompressor(5, IntPtr.Zero, out h)) throw new IOException("Cannot verify compressed payload");
        try {
            var decoded = new byte[original.Length];
            return Decompress(h, compressed, (IntPtr)compressed.Length, decoded, (IntPtr)decoded.Length, out written)
                && written.ToInt64() == original.Length && decoded.SequenceEqual(original);
        } finally { CloseDecompressor(h); }
    }

    const int Block = 64 << 20, Turn = 4 << 20;

    class F { public string Name; public byte[] Data; }
    class P { public int File; public long Off; public int Len; }

    static uint[] table;
    static uint Crc(byte[] d) {
        if (table == null) {
            var t = new uint[256];
            for (uint i = 0; i < 256; ++i) { uint c = i; for (int k = 0; k < 8; ++k) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; }
            table = t;
        }
        uint r = 0xFFFFFFFFu;
        foreach (var b in d) r = table[(r ^ b) & 0xFF] ^ (r >> 8);
        return ~r;
    }
    static byte[] PackBlock(byte[] d) {
        IntPtr h, w;
        if (!CreateCompressor(5, IntPtr.Zero, out h)) throw new Exception("CreateCompressor " + Marshal.GetLastWin32Error());
        uint size = Block;
        if (!SetCompressorInformation(h, 1, ref size, (IntPtr)4)) throw new Exception("block size " + Marshal.GetLastWin32Error());
        var o = new byte[d.Length + (1 << 20)];
        if (!Compress(h, d, (IntPtr)d.Length, o, (IntPtr)o.Length, out w)) throw new Exception("Compress " + Marshal.GetLastWin32Error());
        CloseCompressor(h);
        Array.Resize(ref o, (int)w);
        return o;
    }
    public static string Pack(string dir, string outFile, string cache) {
        Directory.CreateDirectory(cache);
        // Biggest and rarest to change first; Pluto.exe and the small files share the last block.
        string[] first = { "ffmpeg.exe", "ffprobe.exe", "libmpv-2.dll" };
        var names = Directory.GetFiles(dir, "*", SearchOption.AllDirectories).Select(x => x.Substring(dir.Length + 1))
            .OrderBy(x => { int i = Array.IndexOf(first, x); return i < 0 ? 99 : i; }).ThenBy(x => x, StringComparer.Ordinal).ToList();
        var files = names.Select(x => new F { Name = x, Data = File.ReadAllBytes(Path.Combine(dir, x)) }).ToList();
        var pieces = new List<P>();
        int a = names.IndexOf("ffmpeg.exe"), b = names.IndexOf("ffprobe.exe");
        if (a >= 0 && b >= 0)
            for (long o = 0; o < Math.Max(files[a].Data.Length, files[b].Data.Length); o += Turn)
                foreach (int f in new[] { a, b })
                    if (o < files[f].Data.Length) pieces.Add(new P { File = f, Off = o, Len = (int)Math.Min(Turn, files[f].Data.Length - o) });
        for (int f = 0; f < files.Count; ++f)
            if ((f != a && f != b) || a < 0 || b < 0)
                if (files[f].Data.Length > 0) pieces.Add(new P { File = f, Off = 0, Len = files[f].Data.Length });
        long total = pieces.Sum(x => (long)x.Len);
        // Cut the stream into blocks.
        var raw = new List<byte[]>();
        var cur = new MemoryStream();
        foreach (var p in pieces) {
            int at = 0;
            while (at < p.Len) {
                int k = (int)Math.Min(p.Len - at, Block - cur.Length);
                cur.Write(files[p.File].Data, (int)p.Off + at, k);
                at += k;
                if (cur.Length == Block) { raw.Add(cur.ToArray()); cur = new MemoryStream(); }
            }
        }
        if (cur.Length > 0) raw.Add(cur.ToArray());
        var packed = new byte[raw.Count][];
        int fresh = 0;
        Parallel.For(0, raw.Count, new ParallelOptions { MaxDegreeOfParallelism = 3 }, i => {
            string key;
            using (var sha = SHA256.Create()) key = BitConverter.ToString(sha.ComputeHash(raw[i])).Replace("-", "");
            string c = Path.Combine(cache, key + ".lzms");
            if (File.Exists(c) && new FileInfo(c).Length <= Block + (1 << 20)) {
                var cached = File.ReadAllBytes(c);
                if (MatchesInput(cached, raw[i])) { packed[i] = cached; File.SetLastWriteTimeUtc(c, DateTime.UtcNow); return; }
            }
            packed[i] = PackBlock(raw[i]);
            if (!MatchesInput(packed[i], raw[i])) throw new IOException("Payload compression verification failed");
            File.WriteAllBytes(c + ".tmp", packed[i]);
            if (File.Exists(c)) File.Delete(c);
            File.Move(c + ".tmp", c);
            System.Threading.Interlocked.Increment(ref fresh);
        });
        foreach (var old in new DirectoryInfo(cache).GetFiles("*.lzms").OrderByDescending(x => x.LastWriteTimeUtc).Skip(12)) old.Delete();
        using (var w = new BinaryWriter(File.Create(outFile))) {
            w.Write(Encoding.ASCII.GetBytes("PLZ1"));
            w.Write(files.Count); w.Write(pieces.Count); w.Write(raw.Count);
            foreach (var f in files) {
                var n = Encoding.UTF8.GetBytes(f.Name);
                w.Write((ushort)n.Length); w.Write(n); w.Write((long)f.Data.Length); w.Write(Crc(f.Data));
            }
            foreach (var p in pieces) { w.Write(p.File); w.Write(p.Off); w.Write(p.Len); }
            for (int i = 0; i < raw.Count; ++i) { w.Write(raw[i].Length); w.Write(packed[i].Length); }
            foreach (var x in packed) w.Write(x);
        }
        return string.Format("payload {0:n1} MB -> {1:n1} MB ({2} files, {3} blocks, {4} packed now)", total / 1048576.0,
                             new FileInfo(outFile).Length / 1048576.0, files.Count, raw.Count, fresh);
    }
}
