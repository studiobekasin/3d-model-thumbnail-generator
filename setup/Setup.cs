// 3D Model Thumbnail Generator - single-file setup.
// Everything (thumbnail DLLs, render helper, install scripts) is embedded as resources. The exe unpacks
// itself to a private temp folder and drives the same PowerShell scripts that live in installer\.
//
// Command line (optional):  /install  /uninstall  /reset  /save-layout  /restore-layout   run that action on start
//                           /extract <folder>                                              unpack the payload and exit
//                           /check <report.txt>                                            check that thumbnails work
// At start (and after every action) a background check asks Windows for thumbnails of small test files, the way
// Explorer does, and shows whether thumbnails really work (ThumbCheck.cs).
using System;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;
using System.Windows.Forms;

[assembly: AssemblyTitle("3D Model Thumbnail Generator")]
[assembly: AssemblyProduct("3D Model Thumbnail Generator")]
[assembly: AssemblyDescription("Explorer thumbnails for STL, OBJ, STEP, FBX, 3MF, glTF and USDZ files")]
[assembly: AssemblyVersion("1.2.0.0")]
[assembly: AssemblyFileVersion("1.2.0.0")]

static class Program
{
    public const string AppName = "3D Model Thumbnail Generator";

    public static void Extract(string dir)
    {
        Directory.CreateDirectory(dir);
        Assembly asm = Assembly.GetExecutingAssembly();
        foreach (string name in asm.GetManifestResourceNames())
        {
            if (name.EndsWith(".manifest", StringComparison.OrdinalIgnoreCase)) continue;
            using (Stream s = asm.GetManifestResourceStream(name))
            using (FileStream f = File.Create(Path.Combine(dir, name)))
                s.CopyTo(f);
        }
    }

    [STAThread]
    static int Main(string[] args)
    {
        if (args.Length >= 2 && args[0].Equals("/extract", StringComparison.OrdinalIgnoreCase))
        {
            Extract(args[1]);
            return 0;
        }
        if (args.Length >= 2 && args[0].Equals("/check", StringComparison.OrdinalIgnoreCase))
            return ThumbCheck.RunToFile(args[1]);
        if (IntPtr.Size == 4 && Environment.Is64BitOperatingSystem)
        {
            // the 32-bit edition carries only the 32-bit handler, which the 64-bit Explorer cannot load
            MessageBox.Show("This is the 32-bit edition, for 32-bit Windows.\n\nThis PC runs 64-bit Windows: please use the 64-bit edition of " + AppName + ".",
                AppName, MessageBoxButtons.OK, MessageBoxIcon.Information);
            return 1;
        }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Application.Run(new MainForm(args.Length > 0 ? args[0] : null));
        return 0;
    }
}

class MainForm : Form
{
    readonly string work;
    readonly string powershell;
    readonly TextBox log = new TextBox();
    readonly Label status = new Label();
    readonly Label health = new Label();
    readonly LinkLabel healthFix = new LinkLabel(), healthAgain = new LinkLabel();
    readonly ToolTip tips = new ToolTip();
    int healthRun;
    const string HealthHow = "How this is checked: small STL, OBJ and glTF test files are written to a temporary folder and Windows is\n" +
                             "asked for their thumbnails the way Explorer asks (the registered handler runs, a new picture is made).\n" +
                             "The pictures are looked at, then the test files are deleted. Nothing is changed.";
    readonly Button[] buttons;
    readonly Button bInstall = new Button(), bUninstall = new Button(), bReset = new Button(), bSave = new Button(), bRestore = new Button();
    bool busy;

    static string InstalledDll
    {
        get
        {
            return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "TotalThumbs",
                                Environment.Is64BitOperatingSystem ? "TotalThumbs64.dll" : "TotalThumbs32.dll");
        }
    }

    public MainForm(string autoAction)
    {
        work = Path.Combine(Path.GetTempPath(), "3DModelThumbnailGenerator-" + Guid.NewGuid().ToString("N").Substring(0, 12));
        powershell = Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe");

        Text = Program.AppName;
        ClientSize = new Size(660, 500);
        MinimumSize = new Size(560, 450);
        StartPosition = FormStartPosition.CenterScreen;
        Font = new Font("Segoe UI", 9f);

        Label title = new Label();
        title.Text = Program.AppName;
        title.Font = new Font("Segoe UI", 15f, FontStyle.Bold);
        title.AutoSize = true;
        title.Location = new Point(16, 12);

        Label sub = new Label();
        sub.Text = "Explorer thumbnails for STL, OBJ, STEP, FBX, 3MF, glTF / GLB and USDZ files.";
        sub.AutoSize = true;
        sub.Location = new Point(18, 46);

        status.AutoSize = true;
        status.Location = new Point(18, 68);
        status.Font = new Font("Segoe UI", 9f, FontStyle.Bold);

        // the result of the background check: do Explorer thumbnails really work?
        health.Location = new Point(18, 90);
        health.AutoSize = true;
        health.MaximumSize = new Size(624, 0);
        health.UseMnemonic = false;
        health.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;
        foreach (LinkLabel l in new LinkLabel[] { healthFix, healthAgain })
        {
            l.AutoSize = true;
            l.Visible = false;
        }
        healthAgain.Text = "Check again";
        healthFix.LinkClicked += delegate { FixHealth(); };
        healthAgain.LinkClicked += delegate { StartHealthCheck(); };
        tips.AutoPopDelay = 20000;
        tips.SetToolTip(healthAgain, HealthHow);

        Setup(bInstall, "Install / Update", 16, 126, 150);
        Setup(bUninstall, "Uninstall", 172, 126, 110);
        Setup(bReset, "Reset icon cache", 288, 126, 130);
        Setup(bSave, "Save desktop layout", 424, 126, 100);
        Setup(bRestore, "Restore desktop layout", 530, 126, 114);
        bSave.Width = 105; bRestore.Left = 527; bRestore.Width = 117;
        buttons = new Button[] { bInstall, bUninstall, bReset, bSave, bRestore };

        bInstall.Click += delegate { Install(); };
        bUninstall.Click += delegate { Uninstall(); };
        bReset.Click += delegate { Reset(); };
        bSave.Click += delegate { Run("desktop-layout.ps1", "-Save"); };
        bRestore.Click += delegate { Run("desktop-layout.ps1", "-Restore"); };

        Label hint = new Label();
        hint.Text = "Explorer shows thumbnails in Medium icons view or larger. Install, Uninstall and Reset restart Explorer; " +
                    "your desktop icon positions are saved first and put back afterwards.";
        hint.Location = new Point(18, 162);
        hint.Size = new Size(624, 32);
        hint.Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right;

        log.Multiline = true;
        log.ReadOnly = true;
        log.ScrollBars = ScrollBars.Vertical;
        log.Font = new Font("Consolas", 9f);
        log.BackColor = Color.White;
        log.Location = new Point(18, 200);
        log.Size = new Size(624, 282);
        log.Anchor = AnchorStyles.Top | AnchorStyles.Bottom | AnchorStyles.Left | AnchorStyles.Right;

        Controls.AddRange(new Control[] { title, sub, status, health, healthFix, healthAgain, bInstall, bUninstall, bReset, bSave, bRestore, hint, log });

        Load += delegate
        {
            try { Program.Extract(work); }
            catch (Exception ex)
            {
                Log("Could not unpack the installer files: " + ex.Message);
                SetBusy(true);
                return;
            }
            RefreshStatus();
            StartHealthCheck();
            switch ((autoAction ?? "").ToLowerInvariant())
            {
                case "/install": Install(); break;
                case "/uninstall": Uninstall(); break;
                case "/reset": Reset(); break;
                case "/save-layout": Run("desktop-layout.ps1", "-Save"); break;
                case "/restore-layout": Run("desktop-layout.ps1", "-Restore"); break;
            }
        };
        FormClosing += delegate(object s, FormClosingEventArgs e)
        {
            if (busy)
            {
                MessageBox.Show("Please wait until the current action has finished.", Program.AppName, MessageBoxButtons.OK, MessageBoxIcon.Information);
                e.Cancel = true;
                return;
            }
            try { Directory.Delete(work, true); } catch { }
        };
    }

    static void Setup(Button b, string text, int x, int y, int w)
    {
        b.Text = text;
        b.Location = new Point(x, y);
        b.Size = new Size(w, 30);
        b.UseVisualStyleBackColor = true;
    }

    void RefreshStatus()
    {
        bool installed = File.Exists(InstalledDll);
        status.Text = installed ? "Status: installed" : "Status: not installed";
        status.ForeColor = installed ? Color.FromArgb(0, 128, 0) : Color.FromArgb(160, 90, 0);
        bUninstall.Enabled = !busy && installed;
    }

    // ---- background check: do Explorer thumbnails really work?
    void StartHealthCheck()
    {
        if (busy || IsDisposed) return;
        int my = ++healthRun;
        ShowHealth(new ThumbCheck.Report { State = ThumbCheck.State.Checking, Headline = "Checking in the background that Explorer thumbnails work ..." });
        ThumbCheck.Start(delegate(ThumbCheck.Report r)
        {
            try
            {
                BeginInvoke((MethodInvoker)delegate
                {
                    if (my != healthRun) return;
                    ShowHealth(r);
                    if (r.State == ThumbCheck.State.NotInstalled) return;
                    Log("Thumbnail check: " + r.Headline);
                    foreach (string d in r.Details) Log("  " + d);
                    Log("");
                });
            }
            catch (InvalidOperationException) { }  // the window has closed
        });
    }

    void ShowHealth(ThumbCheck.Report r)
    {
        string mark;
        Color c;
        switch (r.State)
        {
            case ThumbCheck.State.Ok: mark = "\u2713"; c = Color.FromArgb(21, 128, 61); break;
            case ThumbCheck.State.Warning: mark = "!"; c = Color.FromArgb(180, 83, 9); break;
            case ThumbCheck.State.Failed: mark = "\u2717"; c = Color.FromArgb(185, 28, 28); break;
            default: mark = "\u2022"; c = Color.FromArgb(71, 85, 105); break;
        }
        health.Text = mark + "  " + r.Headline;
        health.ForeColor = c;
        tips.SetToolTip(health, (r.Details.Count > 0 ? string.Join("\n", r.Details.ToArray()) + "\n\n" : "") + HealthHow);
        // the links go on the status line, after "Status: installed"
        healthFix.Text = r.FixText ?? "";
        healthFix.Tag = r.Fix;
        healthFix.Visible = r.Fix != null;
        healthAgain.Visible = r.State != ThumbCheck.State.Checking && r.State != ThumbCheck.State.NotInstalled;
        int x = status.Right + 14;
        foreach (LinkLabel l in new LinkLabel[] { healthFix, healthAgain })
        {
            if (!l.Visible) continue;
            l.Location = new Point(x, status.Top);
            x += l.PreferredWidth + 12;
        }
    }

    void FixHealth()
    {
        string fix = healthFix.Tag as string;
        if (fix == "install") { Install(); return; }
        if (fix == "iconsonly")
        {
            try
            {
                ThumbCheck.ShowThumbnailsInExplorer();
                Log("Explorer shows thumbnails again (\"Always show icons, never thumbnails\" is off).");
            }
            catch (Exception e) { Log("Error: " + e.Message); }
            StartHealthCheck();
        }
    }

    void SetBusy(bool value)
    {
        busy = value;
        foreach (Button b in buttons) b.Enabled = !value;
        UseWaitCursor = value;
        if (!value) RefreshStatus();
    }

    void Log(string line)
    {
        log.AppendText(line + Environment.NewLine);
    }

    bool ConfirmRestart(string what)
    {
        return MessageBox.Show(what + "\n\nExplorer will restart: open folder windows will close and the taskbar flickers for a few seconds. " +
                               "Your desktop icon positions are saved first and restored afterwards.\n\nContinue?",
                               Program.AppName, MessageBoxButtons.OKCancel, MessageBoxIcon.Question) == DialogResult.OK;
    }

    void Install()
    {
        if (ConfirmRestart("Install " + Program.AppName + "? Windows will ask for administrator permission once.")) Run("install.ps1", "");
    }

    void Uninstall()
    {
        if (ConfirmRestart("Uninstall " + Program.AppName + " and restore the previous thumbnail handlers?")) Run("uninstall.ps1", "");
    }

    void Reset()
    {
        if (ConfirmRestart("Reset Explorer's thumbnail and icon caches?")) Run("reset-icon-cache.ps1", "");
    }

    void Run(string script, string args)
    {
        if (busy) return;
        string path = Path.Combine(work, script);
        if (!File.Exists(path)) { Log("Missing payload file: " + script); return; }
        SetBusy(true);
        Log("> " + script + " " + args);

        ProcessStartInfo psi = new ProcessStartInfo(powershell,
            "-NoProfile -ExecutionPolicy Bypass -File \"" + path + "\" " + args);
        psi.WorkingDirectory = work;
        psi.UseShellExecute = false;
        psi.CreateNoWindow = true;
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        Encoding enc = Encoding.GetEncoding(CultureInfo.CurrentCulture.TextInfo.OEMCodePage);
        psi.StandardOutputEncoding = enc;
        psi.StandardErrorEncoding = enc;

        Process p = new Process();
        p.StartInfo = psi;
        p.EnableRaisingEvents = true;
        DataReceivedEventHandler onLine = delegate(object s, DataReceivedEventArgs e)
        {
            if (e.Data != null && !IsDisposed) BeginInvoke((MethodInvoker)delegate { Log(e.Data); });
        };
        p.OutputDataReceived += onLine;
        p.ErrorDataReceived += onLine;
        p.Exited += delegate
        {
            int code = p.ExitCode;
            // let the last output lines arrive before reporting
            System.Threading.Thread.Sleep(300);
            if (!IsDisposed) BeginInvoke((MethodInvoker)delegate
            {
                Log(code == 0 ? "Finished." : "Finished with errors (exit code " + code + ").");
                Log("");
                SetBusy(false);
                StartHealthCheck();
            });
        };
        try
        {
            p.Start();
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
        }
        catch (Exception ex)
        {
            Log("Could not start PowerShell: " + ex.Message);
            SetBusy(false);
        }
    }
}
