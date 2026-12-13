// 3D Model Thumbnail Generator - checks in the background that Explorer thumbnails really work.
//
// Looking at the registry is not enough: a handler can be registered and still fail (a DLL that is missing or
// cannot load, a blocked isolation process, a policy, "Always show icons, never thumbnails"). So the check writes
// small STL, OBJ and glTF sample files to a temporary folder and asks Windows' own thumbnail cache for their
// pictures, the way Explorer does: Windows looks up the handler registered for the type, runs it and returns the
// picture. The request forces the handler to run now and the picture is not kept in the cache. A missing or blank
// picture is a failure.
//
//   3D-Model-Thumbnail-Generator.exe /check <report.txt>   the same check from the command line (exit code 0 = works)
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32;

static class ThumbCheck
{
    public enum State { Checking, NotInstalled, Ok, Warning, Failed }

    public class Report
    {
        public State State;
        public string Headline = "";
        public readonly List<string> Details = new List<string>();
        public string Fix;      // null, "install" or "iconsonly"
        public string FixText;  // the link's text
    }

    public const string StreamClsid = "{7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B19}", ItemClsid = "{7B3E1C52-4D2A-4F8B-9C61-2E5A7D0F3B1A}";
    const string ThumbSlot = "{e357fccd-a995-4576-b01f-234630154e96}";
    static readonly string[] Exts = { "stl", "obj", "step", "stp", "fbx", "fpx", "3mf", "glb", "gltf", "usdz" };
    static readonly string[] Sampled = { "stl", "obj", "gltf" };  // gltf: the second handler (files with companions)

    public static void Start(Action<Report> done)
    {
        Thread worker = new Thread(delegate()
        {
            Report r;
            try { r = Run(); }
            catch (Exception e) { r = new Report { State = State.Warning, Headline = "The thumbnail check could not run: " + e.Message }; }
            done(r);
        });
        worker.IsBackground = true;
        worker.SetApartmentState(ApartmentState.STA);  // the shell's thumbnail objects want a single-threaded apartment
        worker.Start();
    }

    public static int RunToFile(string file)
    {
        Report r = Run();
        List<string> lines = new List<string>();
        lines.Add(r.State.ToString().ToUpperInvariant() + ": " + r.Headline);
        lines.AddRange(r.Details);
        File.WriteAllLines(file, lines.ToArray(), Encoding.UTF8);
        return r.State == State.Ok ? 0 : r.State == State.NotInstalled ? 2 : 1;
    }

    static bool Ours(string v)
    {
        return v != null && (v.Equals(StreamClsid, StringComparison.OrdinalIgnoreCase) || v.Equals(ItemClsid, StringComparison.OrdinalIgnoreCase));
    }

    static Report Run()
    {
        Report r = new Report();
        string dll = HandlerDll();
        if (dll == null)
        {
            r.State = State.NotInstalled;
            r.Headline = "Not installed yet: press Install / Update.";
            return r;
        }

        // 1. Windows settings that hide every thumbnail
        string policy = ThumbnailPolicy();
        if (policy != null)
        {
            r.State = State.Failed;
            r.Headline = "A Windows policy switches thumbnails off (" + policy + "). Only an administrator can change it.";
            return r;
        }
        if (IconsOnly)
        {
            r.State = State.Failed;
            r.Headline = "Explorer is set to \"Always show icons, never thumbnails\".";
            r.Fix = "iconsonly";
            r.FixText = "Show thumbnails";
            return r;
        }
        if (!File.Exists(dll))
        {
            r.State = State.Failed;
            r.Headline = "The thumbnail handler is registered but " + Path.GetFileName(dll) + " is missing.";
            r.Fix = "install";
            r.FixText = "Repair (Install / Update)";
            return r;
        }

        // 2. which types other programs show now
        List<string> taken = new List<string>();
        string firstName = null;
        foreach (string ext in Exts)
        {
            string h = EffectiveHandler(ext);
            if (Ours(h)) continue;
            taken.Add(ext);
            string name = h.Length == 0 ? "no handler" : ClsidName(h);
            if (firstName == null) firstName = name;
            r.Details.Add("." + ext + ": shown by " + name);
        }

        // 3. real thumbnails, made by Windows, of sample files
        List<string> tested = new List<string>(), failed = new List<string>();
        string firstError = null;
        long totalMs = 0;
        string dir = Path.Combine(Path.GetTempPath(), "3D thumbnail check " + Guid.NewGuid().ToString("N").Substring(0, 8));
        try
        {
            Directory.CreateDirectory(dir);
            foreach (string ext in Sampled)
            {
                if (taken.Contains(ext)) continue;
                ShellThumb.Result t = ShellThumb.Extract(Samples.Write(dir, ext), 256);
                totalMs += t.Ms;
                if (t.Ok)
                {
                    tested.Add(ext);
                    r.Details.Add("." + ext + ": Windows made a " + t.Width + " x " + t.Height + " thumbnail of a test file (" + t.Ms + " ms).");
                }
                else
                {
                    failed.Add(ext);
                    if (firstError == null) firstError = t.Error;
                    r.Details.Add("." + ext + ": no thumbnail from Windows for a test file: " + t.Error + ".");
                }
            }
        }
        finally
        {
            try { Directory.Delete(dir, true); } catch { }
        }

        if (failed.Count > 0)
        {
            r.State = State.Failed;
            r.Headline = "Windows could not make a thumbnail of a test " + Join(failed) + " file: " + firstError + ".";
            r.Fix = "install";
            r.FixText = "Repair (Install / Update)";
            return r;
        }
        if (taken.Count > 0)
        {
            r.State = State.Warning;
            r.Headline = taken.Count + (taken.Count == 1 ? " type is" : " types are") + " shown by another program now (." + taken[0] + ": " + firstName +
                         (taken.Count > 1 ? " ..." : "") + "). The repair task takes them back at the next sign-in." +
                         (tested.Count > 0 ? " " + Join(tested) + " work." : "");
            r.Fix = "install";
            r.FixText = "Take them back now";
            return r;
        }
        r.State = State.Ok;
        r.Headline = "Thumbnails work: Windows just made thumbnails of test " + Join(tested) + " files with this program (" +
                     (totalMs / 1000.0).ToString("0.0", CultureInfo.InvariantCulture) + " s). All " + Exts.Length + " types use it.";
        return r;
    }

    static string Join(List<string> exts)
    {
        List<string> l = exts.ConvertAll(e => "." + e.ToUpperInvariant().Replace("GLTF", "glTF"));
        if (l.Count == 1) return l[0];
        return string.Join(", ", l.GetRange(0, l.Count - 1).ToArray()) + " and " + l[l.Count - 1];
    }

    // ---- registry (the per-user part wins over the machine part, as in Explorer)
    static RegistryKey User() { return RegistryKey.OpenBaseKey(RegistryHive.CurrentUser, RegistryView.Registry64); }
    static RegistryKey Machine() { return RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64); }

    static object Get(Func<RegistryKey> root, string sub, string name)
    {
        try
        {
            using (RegistryKey b = root())
            using (RegistryKey k = b.OpenSubKey(sub))
                return k == null ? null : k.GetValue(name);
        }
        catch { return null; }
    }
    static string Classes(string sub, string name)
    {
        string v = Get(User, @"Software\Classes\" + sub, name) as string;
        return !string.IsNullOrEmpty(v) ? v : Get(Machine, @"Software\Classes\" + sub, name) as string;
    }
    static string Slot(string key)
    {
        string v = Classes(key + @"\ShellEx\" + ThumbSlot, "");
        return string.IsNullOrEmpty(v) ? null : v;
    }

    // the handler Explorer uses for this extension right now ("" when none)
    static string EffectiveHandler(string ext)
    {
        string dot = "." + ext;
        string uc = Get(User, @"Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\" + dot + @"\UserChoice", "ProgId") as string;
        string def = Classes(dot, "");
        foreach (string p in new string[] { uc, def })
        {
            if (string.IsNullOrEmpty(p)) continue;
            string v = Slot(p);
            if (v != null) return v;
        }
        return Slot(dot) ?? Slot(@"SystemFileAssociations\" + dot) ?? "";
    }

    static string ClsidName(string clsid)
    {
        string n = Classes(@"CLSID\" + clsid, "");
        return string.IsNullOrEmpty(n) ? clsid : n;
    }

    static string HandlerDll()
    {
        string v = Classes(@"CLSID\" + StreamClsid + @"\InprocServer32", "");
        return string.IsNullOrEmpty(v) ? null : Environment.ExpandEnvironmentVariables(v);
    }

    const string Adv = @"Software\Microsoft\Windows\CurrentVersion\Explorer\Advanced";

    static bool IconsOnly
    {
        get
        {
            object v = Get(User, Adv, "IconsOnly");
            return v is int && (int)v == 1;
        }
    }

    [DllImport("shell32.dll")]
    static extern void SHChangeNotify(int eventId, int flags, IntPtr item1, IntPtr item2);

    public static void ShowThumbnailsInExplorer()
    {
        using (RegistryKey u = User())
        using (RegistryKey k = u.CreateSubKey(Adv)) k.SetValue("IconsOnly", 0, RegistryValueKind.DWord);
        SHChangeNotify(0x08000000 /*SHCNE_ASSOCCHANGED*/, 0, IntPtr.Zero, IntPtr.Zero);
    }

    static string ThumbnailPolicy()
    {
        string[] keys = { @"Software\Microsoft\Windows\CurrentVersion\Policies\Explorer", @"Software\Policies\Microsoft\Windows\Explorer" };
        foreach (Func<RegistryKey> root in new Func<RegistryKey>[] { User, Machine })
            foreach (string sub in keys)
            {
                object v = Get(root, sub, "DisableThumbnails");
                if (v is int && (int)v == 1) return "DisableThumbnails";
            }
        return null;
    }
}

// Small valid 3D files: an octahedron, so that a working handler gives a clearly visible picture.
static class Samples
{
    static readonly float[][] V = { new float[] { 1, 0, 0 }, new float[] { -1, 0, 0 }, new float[] { 0, 1, 0 }, new float[] { 0, -1, 0 }, new float[] { 0, 0, 1.4f }, new float[] { 0, 0, -1.4f } };
    static readonly int[][] F = { new[] { 0, 2, 4 }, new[] { 2, 1, 4 }, new[] { 1, 3, 4 }, new[] { 3, 0, 4 }, new[] { 2, 0, 5 }, new[] { 1, 2, 5 }, new[] { 3, 1, 5 }, new[] { 0, 3, 5 } };

    public static string Write(string dir, string ext)
    {
        string path = Path.Combine(dir, "sample." + ext);
        CultureInfo ci = CultureInfo.InvariantCulture;
        StringBuilder sb = new StringBuilder();
        switch (ext)
        {
            case "stl":
                using (BinaryWriter w = new BinaryWriter(File.Create(path)))
                {
                    w.Write(new byte[80]);
                    w.Write((uint)F.Length);
                    foreach (int[] f in F)
                    {
                        float[] a = V[f[0]], b = V[f[1]], c = V[f[2]];
                        foreach (float x in Normal(a, b, c)) w.Write(x);
                        foreach (float[] p in new[] { a, b, c }) foreach (float x in p) w.Write(x);
                        w.Write((ushort)0);
                    }
                }
                return path;
            case "obj":
                foreach (float[] p in V) sb.AppendFormat(ci, "v {0} {1} {2}\n", p[0], p[1], p[2]);
                foreach (int[] f in F) sb.AppendFormat(ci, "f {0} {1} {2}\n", f[0] + 1, f[1] + 1, f[2] + 1);
                break;
            case "gltf":
            {
                MemoryStream m = new MemoryStream();
                BinaryWriter w = new BinaryWriter(m);
                foreach (float[] p in V) foreach (float x in p) w.Write(x);
                foreach (int[] f in F) foreach (int i in f) w.Write((ushort)i);
                w.Flush();
                byte[] buf = m.ToArray();
                sb.Append("{\"asset\":{\"version\":\"2.0\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0}],");
                sb.Append("\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1}]}],");
                sb.Append("\"buffers\":[{\"byteLength\":" + buf.Length + ",\"uri\":\"data:application/octet-stream;base64," + Convert.ToBase64String(buf) + "\"}],");
                sb.Append("\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":72,\"target\":34962},{\"buffer\":0,\"byteOffset\":72,\"byteLength\":48,\"target\":34963}],");
                sb.Append("\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":6,\"type\":\"VEC3\",\"min\":[-1,-1,-1.4],\"max\":[1,1,1.4]},");
                sb.Append("{\"bufferView\":1,\"componentType\":5123,\"count\":24,\"type\":\"SCALAR\"}]}");
                break;
            }
            default:
                return null;
        }
        File.WriteAllText(path, sb.ToString(), new UTF8Encoding(false));
        return path;
    }

    static float[] Normal(float[] a, float[] b, float[] c)
    {
        float ux = b[0] - a[0], uy = b[1] - a[1], uz = b[2] - a[2], vx = c[0] - a[0], vy = c[1] - a[1], vz = c[2] - a[2];
        float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
        float l = (float)Math.Sqrt(nx * nx + ny * ny + nz * nz);
        return l > 0 ? new[] { nx / l, ny / l, nz / l } : new float[] { 0, 0, 1 };
    }
}

// Asks Windows' thumbnail cache for the thumbnail of one file, like Explorer, forcing the handler to run now
// and not keeping the result.
static class ShellThumb
{
    public class Result
    {
        public bool Ok;
        public int Width, Height;
        public long Ms;
        public string Error;
    }

    [ComImport, Guid("43826d1e-e718-42ee-bc55-a1e261c37bfe"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IShellItem
    {
        void BindToHandler(IntPtr pbc, ref Guid bhid, ref Guid riid, out IntPtr ppv);
        void GetParent(out IntPtr ppsi);
        void GetDisplayName(uint sigdn, out IntPtr name);
        void GetAttributes(uint mask, out uint attrs);
        void Compare(IntPtr psi, uint hint, out int order);
    }

    [ComImport, Guid("091162a4-bc96-411f-aae8-c5122cd03363"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface ISharedBitmap
    {
        [PreserveSig] int GetSharedBitmap(out IntPtr hbm);
    }

    [ComImport, Guid("F676C15D-596A-4ce2-8234-33996F445DB1"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IThumbnailCache
    {
        [PreserveSig] int GetThumbnail(IShellItem item, uint size, uint flags, out ISharedBitmap bitmap, IntPtr outFlags, IntPtr id);
    }

    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    static extern int SHCreateItemFromParsingName(string path, IntPtr pbc, ref Guid riid, out IShellItem item);

    [StructLayout(LayoutKind.Sequential)]
    struct BITMAP { public int bmType, bmWidth, bmHeight, bmWidthBytes; public ushort bmPlanes, bmBitsPixel; public IntPtr bmBits; }
    [StructLayout(LayoutKind.Sequential)]
    struct BITMAPINFOHEADER
    {
        public int biSize, biWidth, biHeight;
        public ushort biPlanes, biBitCount;
        public int biCompression, biSizeImage, biXPelsPerMeter, biYPelsPerMeter, biClrUsed, biClrImportant;
    }
    [DllImport("gdi32.dll")] static extern int GetObject(IntPtr h, int size, out BITMAP bm);
    [DllImport("gdi32.dll")] static extern int GetDIBits(IntPtr dc, IntPtr bmp, uint start, uint lines, [Out] int[] bits, ref BITMAPINFOHEADER bi, uint usage);
    [DllImport("user32.dll")] static extern IntPtr GetDC(IntPtr wnd);
    [DllImport("user32.dll")] static extern int ReleaseDC(IntPtr wnd, IntPtr dc);

    static readonly Guid LocalThumbnailCache = new Guid("50EF4544-AC9F-4A8E-B21B-8A26180DB13F");
    const uint WTS_FORCEEXTRACTION = 0x4, WTS_EXTRACTDONOTCACHE = 0x20;

    public static Result Extract(string path, int size)
    {
        Result r = new Result();
        Stopwatch sw = Stopwatch.StartNew();
        IShellItem item = null;
        IThumbnailCache cache = null;
        ISharedBitmap shared = null;
        try
        {
            Guid iid = typeof(IShellItem).GUID;
            int hr = SHCreateItemFromParsingName(path, IntPtr.Zero, ref iid, out item);
            if (hr < 0) { r.Error = Explain(hr); return r; }
            cache = (IThumbnailCache)Activator.CreateInstance(Type.GetTypeFromCLSID(LocalThumbnailCache));
            hr = cache.GetThumbnail(item, (uint)size, WTS_FORCEEXTRACTION | WTS_EXTRACTDONOTCACHE, out shared, IntPtr.Zero, IntPtr.Zero);
            if (hr < 0 || shared == null) { r.Error = Explain(hr < 0 ? hr : unchecked((int)0x8004B200)); return r; }
            IntPtr hbm;
            hr = shared.GetSharedBitmap(out hbm);
            if (hr < 0 || hbm == IntPtr.Zero) { r.Error = Explain(hr < 0 ? hr : unchecked((int)0x8004B200)); return r; }
            int[] px = Pixels(hbm, out r.Width, out r.Height);
            if (!HasPicture(px)) { r.Error = "the picture came back empty"; return r; }
            r.Ok = true;
            return r;
        }
        catch (Exception e)
        {
            r.Error = e is COMException ? Explain(((COMException)e).ErrorCode) : e.Message;
            return r;
        }
        finally
        {
            r.Ms = sw.ElapsedMilliseconds;
            if (shared != null) Marshal.ReleaseComObject(shared);
            if (cache != null) Marshal.ReleaseComObject(cache);
            if (item != null) Marshal.ReleaseComObject(item);
        }
    }

    static int[] Pixels(IntPtr hbm, out int w, out int h)
    {
        BITMAP bm;
        w = h = 0;
        if (GetObject(hbm, Marshal.SizeOf(typeof(BITMAP)), out bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight == 0) return null;
        w = bm.bmWidth;
        h = Math.Abs(bm.bmHeight);
        BITMAPINFOHEADER bi = new BITMAPINFOHEADER { biSize = Marshal.SizeOf(typeof(BITMAPINFOHEADER)), biWidth = w, biHeight = -h, biPlanes = 1, biBitCount = 32 };
        int[] px = new int[w * h];
        IntPtr dc = GetDC(IntPtr.Zero);
        try { if (GetDIBits(dc, hbm, 0, (uint)h, px, ref bi, 0) == 0) return null; }
        finally { ReleaseDC(IntPtr.Zero, dc); }
        return px;
    }

    // a real picture: not one flat colour
    static bool HasPicture(int[] px)
    {
        if (px == null || px.Length < 16) return false;
        int first = px[0] & 0xFFFFFF, differ = 0;
        foreach (int p in px)
            if ((p & 0xFFFFFF) != first && ++differ > px.Length / 200) return true;
        return false;
    }

    static string Explain(int hr)
    {
        switch ((uint)hr)
        {
            case 0x8004B200: return "the handler gave no picture";
            case 0x8004B201: return "the handler took too long";
            case 0x8004B202: return "Windows' thumbnail process could not start";
            case 0x8004B206: return "Windows blocked the thumbnail";
            case 0x80040154: return "the handler is not registered";
            case 0x8007007E: return "the handler's DLL could not be loaded";
            case 0x800700C1: return "the handler's DLL does not fit this Windows (32-bit / 64-bit)";
            case 0x80070005: return "access denied";
            case 0x80070002: return "file not found";
        }
        return "error 0x" + hr.ToString("X8");
    }
}
