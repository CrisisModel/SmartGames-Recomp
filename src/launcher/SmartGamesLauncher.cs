using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Interop;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Threading;
using WinForms = System.Windows.Forms;
using Microsoft.Win32;

namespace SmartGamesLauncher {

    public class GameSpec {
        public string Id;
        public string Title;
        public string ShortTag;
        public string Year;
        public string Arch;
        public string Subtitle;
        public string ExeName;
        public string MarkerExe;
        public string[] ReqData;
        public string[] DefaultDirs;
        public string AccentHex;
        public string IconFallback;
    }

    public class GameBuildInfo {
        public bool IsReady;
        public bool NeedsRebuild;
        public string ChangedSourceFile;
        public string ExePath;
        public string FolderPath;
        public string SourcePath;
        public string IconPath;
    }

    public class BuildJob {
        public string GameId;
        public string Source;
        public string Label;
    }

    public class PrereqStatus {
        public bool HasPython;
        public string PythonVer;
        public bool HasClang;
        public string ClangVer;
    }

    public class LauncherConfig {
        public string OutDir { get; set; }
        public bool StartMuted { get; set; }
        public bool HiResFonts { get; set; }
        public bool LogExpanded { get; set; }
        public Dictionary<string, string> Sources { get; set; }

        public LauncherConfig() {
            OutDir = "dist";
            StartMuted = false;
            HiResFonts = false;
            LogExpanded = false;
            Sources = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        }
    }

    internal static class NativeIconHelper {
        [DllImport("gdi32.dll")]
        private static extern bool DeleteObject(IntPtr hObject);

        public static BitmapSource LoadIconFromFile(string path) {
            if (string.IsNullOrEmpty(path) || !File.Exists(path)) return null;
            try {
                Icon ico = null;
                if (path.EndsWith(".ico", StringComparison.OrdinalIgnoreCase)) {
                    ico = new Icon(path, 48, 48);
                } else {
                    ico = Icon.ExtractAssociatedIcon(path);
                }
                if (ico == null) return null;
                using (ico)
                using (Bitmap bmp = ico.ToBitmap()) {
                    IntPtr hBitmap = bmp.GetHbitmap();
                    try {
                        BitmapSource src = Imaging.CreateBitmapSourceFromHBitmap(
                            hBitmap, IntPtr.Zero, Int32Rect.Empty,
                            BitmapSizeOptions.FromEmptyOptions());
                        src.Freeze();
                        return src;
                    } finally {
                        DeleteObject(hBitmap);
                    }
                }
            } catch {
                return null;
            }
        }
    }

    internal class ProcessRunner {
        private Process _proc;
        private readonly ConcurrentQueue<string> _lines = new ConcurrentQueue<string>();
        private volatile bool _exited = false;
        private volatile int _exitCode = 0;

        public bool IsRunning { get { return _proc != null && !_exited; } }
        public bool HasExited { get { return _exited; } }
        public int ExitCode { get { return _exitCode; } }

        public void Start(string fileName, string arguments, string workingDir) {
            _exited = false;
            _exitCode = 0;
            string dummy;
            while (_lines.TryDequeue(out dummy)) { }

            ProcessStartInfo psi = new ProcessStartInfo();
            psi.FileName = fileName;
            psi.Arguments = arguments;
            psi.WorkingDirectory = workingDir;
            psi.UseShellExecute = false;
            psi.CreateNoWindow = true;
            psi.RedirectStandardOutput = true;
            psi.RedirectStandardError = true;

            _proc = new Process();
            _proc.StartInfo = psi;
            _proc.EnableRaisingEvents = true;
            _proc.OutputDataReceived += delegate(object s, DataReceivedEventArgs e) {
                if (e.Data != null) _lines.Enqueue(e.Data);
            };
            _proc.ErrorDataReceived += delegate(object s, DataReceivedEventArgs e) {
                if (e.Data != null) _lines.Enqueue("[ERR] " + e.Data);
            };
            _proc.Exited += delegate(object s, EventArgs e) {
                try { _exitCode = _proc.ExitCode; } catch { _exitCode = -1; }
                _exited = true;
            };

            _proc.Start();
            _proc.BeginOutputReadLine();
            _proc.BeginErrorReadLine();
        }

        public List<string> DrainLines() {
            List<string> list = new List<string>();
            string line;
            while (_lines.TryDequeue(out line)) {
                list.Add(line);
            }
            return list;
        }

        public void Cancel() {
            if (_proc == null || _exited) return;
            try {
                int pid = _proc.Id;
                ProcessStartInfo tk = new ProcessStartInfo("taskkill", "/PID " + pid + " /T /F");
                tk.CreateNoWindow = true;
                tk.UseShellExecute = false;
                Process p = Process.Start(tk);
                if (p != null) p.WaitForExit(3000);
            } catch {
                try { _proc.Kill(); } catch { }
            }
            _exited = true;
            _exitCode = -999;
        }
    }

    public class LauncherApp {
        private static readonly GameSpec[] Games = new GameSpec[] {
            new GameSpec {
                Id = "sg1",
                Title = "Smart Games Challenge #1",
                ShortTag = "SG1",
                Year = "1995",
                Arch = "Win16 -> x64",
                Subtitle = "20 classic mind-bending puzzles including Car Jam, Word Melt, Warehouse & Dice",
                ExeName = "SmartGamesPC1",
                MarkerExe = "SGC1.EXE",
                ReqData = new string[] { "SGC1D1.DLL" },
                DefaultDirs = new string[] { "SmartGames - Puzzle Challenge", @"dumps\sg1" },
                AccentHex = "#3B82F6",
                IconFallback = @"build\sg1.ico"
            },
            new GameSpec {
                Id = "sg2",
                Title = "Smart Games Puzzle Challenge 2",
                ShortTag = "SG2",
                Year = "1997",
                Arch = "PE32 -> x64",
                Subtitle = "20 puzzle modules with full music, SFX & high-speed native 64-bit rendering",
                ExeName = "SmartGamesPC2",
                MarkerExe = "Sgpc2.exe",
                ReqData = new string[] { "Sgpc2.ppk" },
                DefaultDirs = new string[] { "SmartGames - Puzzle Challenge 2", @"dumps\sg2" },
                AccentHex = "#8B5CF6",
                IconFallback = @"data\PC2.ICO"
            },
            new GameSpec {
                Id = "sg3",
                Title = "Smart Games Puzzle Challenge 3",
                ShortTag = "SG3",
                Year = "1998",
                Arch = "PE32 -> x64",
                Subtitle = "20 puzzle modules with enhanced visuals, native 64-bit mixer & crisp scaling",
                ExeName = "SmartGamesPC3",
                MarkerExe = "sgpc3.exe",
                ReqData = new string[] { "Sgpc3.PPK" },
                DefaultDirs = new string[] { "SmartGames - Puzzle Challenge 3", @"dumps\sg3" },
                AccentHex = "#EC4899",
                IconFallback = @"data\pc3.ico"
            },
            new GameSpec {
                Id = "sgwp",
                Title = "Smart Games Word Puzzles",
                ShortTag = "WP",
                Year = "1996",
                Arch = "Win16 -> x64",
                Subtitle = "Crossed Words, Word Melt, Word Hunter & Scanagrams with 300,000+ word list",
                ExeName = "SmartGamesWordPuzzles",
                MarkerExe = "SGWP1.EXE",
                ReqData = new string[] { "WPMAIN.DLL", "WPPUZZLE.DLL" },
                DefaultDirs = new string[] { "SGWordPuzzles", @"dumps\sgwp" },
                AccentHex = "#10B981",
                IconFallback = @"build\sgwp.ico"
            },
            new GameSpec {
                Id = "sgsj",
                Title = "Smart Games StrataJams",
                ShortTag = "SJ",
                Year = "1997",
                Arch = "Win16 -> x64",
                Subtitle = "Car Jam, Warehouse, Sliding Tiles, Marble Jump, Cash Crop & Traffic",
                ExeName = "SmartGamesStrataJams",
                MarkerExe = "SGSJ.EXE",
                ReqData = new string[] { "SJMAIN.DLL", "SGSJ.PAK" },
                DefaultDirs = new string[] { "SGStrataJams", "SGStratajams", @"dumps\sgsj" },
                AccentHex = "#F59E0B",
                IconFallback = @"build\sgsj.ico"
            }
        };

        private string _rootDir;
        private string _configPath;
        private string _screenshotOut;
        private LauncherConfig _config = new LauncherConfig();
        private PrereqStatus _prereqs = new PrereqStatus();
        private readonly ProcessRunner _runner = new ProcessRunner();
        private readonly Queue<BuildJob> _buildQueue = new Queue<BuildJob>();
        private BuildJob _activeJob = null;
        private DispatcherTimer _pollTimer;

        private Window _window;
        private System.Windows.Controls.Image _imgHeaderIcon;
        private Border _fallbackHeaderBar;
        private Ellipse _dotPython, _dotClang;
        private TextBlock _txtPython, _txtClang, _txtBanner, _txtReadyCount, _txtStatus;
        private Button _btnInstallTools, _btnRefresh, _btnAddIso, _btnAddFolder, _btnScanDrives, _btnBuildAll;
        private Button _btnOutDir, _btnOpenDist, _btnCancelBuild, _btnToggleLog, _btnClearLog;
        private CheckBox _chkMuted, _chkHiResFonts;
        private Border _dropBanner, _logPanel;
        private StackPanel _gameCardsPanel;
        private ProgressBar _buildProgress;
        private TextBox _txtLog;

        [STAThread]
        public static int Main(string[] args) {
            string screenshot = null;
            for (int i = 0; i < args.Length; i++) {
                if ((args[i].Equals("--screenshot", StringComparison.OrdinalIgnoreCase) ||
                     args[i].Equals("-ScreenshotPath", StringComparison.OrdinalIgnoreCase)) && i + 1 < args.Length) {
                    screenshot = args[++i];
                }
            }

            try {
                Application app = new Application();
                LauncherApp launcher = new LauncherApp(screenshot);
                launcher.Run(app);
                return 0;
            } catch (Exception ex) {
                MessageBox.Show("Smart Games Launcher encountered an error:\n\n" + ex.Message,
                    "Smart Games Launcher", MessageBoxButton.OK, MessageBoxImage.Error);
                return 1;
            }
        }

        public LauncherApp(string screenshotOut) {
            _screenshotOut = screenshotOut;
            _rootDir = ResolveRootDir();
            _configPath = System.IO.Path.Combine(_rootDir, "launcher_config.json");
            LoadConfig();
        }

        private static string ResolveRootDir() {
            string baseDir = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\', '/');
            if (File.Exists(System.IO.Path.Combine(baseDir, "recomp.ps1"))) return baseDir;
            DirectoryInfo parent = Directory.GetParent(baseDir);
            if (parent != null && File.Exists(System.IO.Path.Combine(parent.FullName, "recomp.ps1"))) {
                return parent.FullName;
            }
            return baseDir;
        }

        private string ResolveOutDir() {
            string od = string.IsNullOrWhiteSpace(_config.OutDir) ? "dist" : _config.OutDir;
            if (System.IO.Path.IsPathRooted(od)) return od;
            return System.IO.Path.Combine(_rootDir, od);
        }

        private void LoadConfig() {
            if (!File.Exists(_configPath)) return;
            try {
                string json = File.ReadAllText(_configPath, Encoding.UTF8);
                JavaScriptSerializer ser = new JavaScriptSerializer();
                LauncherConfig loaded = ser.Deserialize<LauncherConfig>(json);
                if (loaded != null) {
                    _config = loaded;
                    if (string.IsNullOrWhiteSpace(_config.OutDir)) _config.OutDir = "dist";
                    if (_config.Sources == null) {
                        _config.Sources = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
                    } else {
                        _config.Sources = new Dictionary<string, string>(_config.Sources, StringComparer.OrdinalIgnoreCase);
                    }
                }
            } catch { }
        }

        private void SaveConfig() {
            try {
                JavaScriptSerializer ser = new JavaScriptSerializer();
                string json = ser.Serialize(_config);
                File.WriteAllText(_configPath, json, Encoding.UTF8);
            } catch { }
        }

        private static SolidColorBrush BrushFromHex(string hex) {
            return (SolidColorBrush)(new BrushConverter().ConvertFromString(hex));
        }

        private static void RefreshEnvPath() {
            string machine = Environment.GetEnvironmentVariable("Path", EnvironmentVariableTarget.Machine);
            string user = Environment.GetEnvironmentVariable("Path", EnvironmentVariableTarget.User);
            string combined = "";
            if (!string.IsNullOrEmpty(machine)) combined = machine;
            if (!string.IsNullOrEmpty(user)) combined = string.IsNullOrEmpty(combined) ? user : (combined + ";" + user);
            if (!string.IsNullOrEmpty(combined)) Environment.SetEnvironmentVariable("Path", combined);
        }

        private static string FindOnPath(string exeName) {
            string pathEnv = Environment.GetEnvironmentVariable("Path") ?? "";
            string[] dirs = pathEnv.Split(new char[] { ';' }, StringSplitOptions.RemoveEmptyEntries);
            foreach (string rawDir in dirs) {
                string d = rawDir.Trim().Trim('"');
                if (string.IsNullOrEmpty(d)) continue;
                try {
                    string full = System.IO.Path.Combine(d, exeName);
                    if (File.Exists(full)) return full;
                } catch { }
            }
            return null;
        }

        private static string RunVersionProbe(string exePath, string args) {
            try {
                ProcessStartInfo psi = new ProcessStartInfo(exePath, args);
                psi.UseShellExecute = false;
                psi.CreateNoWindow = true;
                psi.RedirectStandardOutput = true;
                psi.RedirectStandardError = true;
                using (Process p = Process.Start(psi)) {
                    string o = p.StandardOutput.ReadLine();
                    if (string.IsNullOrWhiteSpace(o)) o = p.StandardError.ReadLine();
                    p.WaitForExit(2000);
                    return o ?? "";
                }
            } catch {
                return "";
            }
        }

        private static PrereqStatus CheckPrerequisites() {
            RefreshEnvPath();
            PrereqStatus st = new PrereqStatus();
            string[] pyNames = new string[] { "python.exe", "python3.exe", "py.exe" };
            foreach (string pn in pyNames) {
                string p = FindOnPath(pn);
                if (p != null) {
                    string ver = RunVersionProbe(p, "--version");
                    if (!string.IsNullOrEmpty(ver) && ver.IndexOf("Python", StringComparison.OrdinalIgnoreCase) >= 0) {
                        st.HasPython = true;
                        st.PythonVer = ver.Trim();
                        break;
                    }
                }
            }
            string clang = FindOnPath("clang.exe");
            if (clang != null) {
                st.HasClang = true;
                st.ClangVer = RunVersionProbe(clang, "--version").Trim();
            }
            return st;
        }

        private static string FindFileCI(string root, string fileName, int maxDepth) {
            if (string.IsNullOrEmpty(root) || !Directory.Exists(root)) return null;
            return FindFileCIRecursive(root, fileName, 0, maxDepth);
        }

        private static string FindFileCIRecursive(string dir, string fileName, int depth, int maxDepth) {
            try {
                foreach (string f in Directory.GetFiles(dir)) {
                    if (System.IO.Path.GetFileName(f).Equals(fileName, StringComparison.OrdinalIgnoreCase)) {
                        return f;
                    }
                }
                if (depth < maxDepth) {
                    foreach (string sub in Directory.GetDirectories(dir)) {
                        string hit = FindFileCIRecursive(sub, fileName, depth + 1, maxDepth);
                        if (hit != null) return hit;
                    }
                }
            } catch { }
            return null;
        }

        private static string DetectGameFromPath(string path) {
            if (string.IsNullOrEmpty(path)) return null;
            if (Directory.Exists(path)) {
                foreach (GameSpec g in Games) {
                    if (FindFileCI(path, g.MarkerExe, 3) != null) return g.Id;
                }
                return null;
            }
            if (File.Exists(path) && path.EndsWith(".iso", StringComparison.OrdinalIgnoreCase)) {
                string leaf = System.IO.Path.GetFileNameWithoutExtension(path);
                if (Regex.IsMatch(leaf, "strata|sgsj", RegexOptions.IgnoreCase)) return "sgsj";
                if (Regex.IsMatch(leaf, "word|sgwp", RegexOptions.IgnoreCase)) return "sgwp";
                if (Regex.IsMatch(leaf, @"challenge\s*3|sg3|pc3|sgpc3", RegexOptions.IgnoreCase)) return "sg3";
                if (Regex.IsMatch(leaf, @"challenge\s*2|sg2|pc2|sgpc2", RegexOptions.IgnoreCase)) return "sg2";
                if (Regex.IsMatch(leaf, @"challenge(\s*#?1)?$|sg1|pc1|sgc1", RegexOptions.IgnoreCase)) return "sg1";
                return "auto";
            }
            return null;
        }

        private void GetLatestSourceInfo(GameSpec game, out DateTime newestUtc, out string newestName) {
            newestUtc = DateTime.MinValue;
            newestName = "";
            bool isWin16 = (game.Id == "sg1" || game.Id == "sgwp" || game.Id == "sgsj");
            List<string> files = new List<string>();
            try {
                if (isWin16) {
                    string rt16 = System.IO.Path.Combine(_rootDir, @"src\runtime16");
                    if (Directory.Exists(rt16)) {
                        files.AddRange(Directory.GetFiles(rt16, "*.c"));
                        files.AddRange(Directory.GetFiles(rt16, "*.h"));
                    }
                    files.Add(System.IO.Path.Combine(_rootDir, @"src\runtime\display.c"));
                    files.Add(System.IO.Path.Combine(_rootDir, @"src\runtime\display.h"));
                    files.Add(System.IO.Path.Combine(_rootDir, @"tools\recomp16.py"));
                } else {
                    string rt32 = System.IO.Path.Combine(_rootDir, @"src\runtime");
                    if (Directory.Exists(rt32)) {
                        files.AddRange(Directory.GetFiles(rt32, "*.c"));
                        files.AddRange(Directory.GetFiles(rt32, "*.h"));
                    }
                    files.Add(System.IO.Path.Combine(_rootDir, @"tools\recomp.py"));
                }
                foreach (string f in files) {
                    if (!File.Exists(f)) continue;
                    DateTime t = File.GetLastWriteTimeUtc(f);
                    if (t > newestUtc) {
                        newestUtc = t;
                        newestName = System.IO.Path.GetFileName(f);
                    }
                }
            } catch { }
        }

        private GameBuildInfo FindGameBuildInfo(GameSpec game) {
            GameBuildInfo info = new GameBuildInfo();
            string outBase = ResolveOutDir();
            string pkgDir = System.IO.Path.Combine(outBase, game.ExeName);
            string pkgExe = System.IO.Path.Combine(pkgDir, game.ExeName + ".exe");
            string dataDir = System.IO.Path.Combine(pkgDir, "data");

            if (File.Exists(pkgExe)) {
                bool hasData = true;
                foreach (string req in game.ReqData) {
                    if (!File.Exists(System.IO.Path.Combine(dataDir, req))) {
                        hasData = false;
                        break;
                    }
                }
                if (hasData) {
                    info.IsReady = true;
                    info.ExePath = pkgExe;
                    info.FolderPath = pkgDir;
                    DateTime srcUtc;
                    string srcFile;
                    GetLatestSourceInfo(game, out srcUtc, out srcFile);
                    if (srcUtc > File.GetLastWriteTimeUtc(pkgExe).AddSeconds(2)) {
                        info.NeedsRebuild = true;
                        info.ChangedSourceFile = srcFile;
                    }
                }
            }

            string saved;
            if (_config.Sources.TryGetValue(game.Id, out saved) && !string.IsNullOrEmpty(saved)) {
                if (Directory.Exists(saved) || File.Exists(saved)) info.SourcePath = saved;
            }
            if (info.SourcePath == null) {
                foreach (string rel in game.DefaultDirs) {
                    string cand = System.IO.Path.Combine(_rootDir, rel);
                    if (Directory.Exists(cand) && FindFileCI(cand, game.MarkerExe, 3) != null) {
                        info.SourcePath = cand;
                        break;
                    }
                }
            }
            if (info.SourcePath == null) {
                string dumpsDir = System.IO.Path.Combine(_rootDir, "dumps");
                if (Directory.Exists(dumpsDir)) {
                    try {
                        foreach (string entry in Directory.GetFileSystemEntries(dumpsDir)) {
                            if (DetectGameFromPath(entry) == game.Id) {
                                info.SourcePath = entry;
                                break;
                            }
                        }
                    } catch { }
                }
            }

            if (info.ExePath != null) {
                info.IconPath = info.ExePath;
            } else {
                string fb = System.IO.Path.Combine(_rootDir, game.IconFallback);
                if (File.Exists(fb)) info.IconPath = fb;
            }

            return info;
        }

        private const string WindowXaml = @"
<Window xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation'
        xmlns:x='http://schemas.microsoft.com/winfx/2006/xaml'
        Title='Smart Games Collection — Recomp &amp; Launcher'
        Width='1060' Height='790' MinWidth='900' MinHeight='640'
        WindowStartupLocation='CenterScreen'
        Background='#0F172A' Foreground='#F8FAFC'
        AllowDrop='True' UseLayoutRounding='True' SnapsToDevicePixels='True'
        FontFamily='Segoe UI'>

    <Window.Resources>
        <Style x:Key='PrimaryBtn' TargetType='Button'>
            <Setter Property='Background' Value='#2563EB'/>
            <Setter Property='Foreground' Value='#FFFFFF'/>
            <Setter Property='FontWeight' Value='SemiBold'/>
            <Setter Property='FontSize' Value='13'/>
            <Setter Property='Padding' Value='14,7'/>
            <Setter Property='BorderThickness' Value='0'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='6' Padding='{TemplateBinding Padding}'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#3B82F6'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#1D4ED8'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#334155'/>
                                <Setter Property='Foreground' Value='#64748B'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='PlayBtn' TargetType='Button'>
            <Setter Property='Background' Value='#10B981'/>
            <Setter Property='Foreground' Value='#042F2E'/>
            <Setter Property='FontWeight' Value='Bold'/>
            <Setter Property='FontSize' Value='13'/>
            <Setter Property='Padding' Value='16,7'/>
            <Setter Property='BorderThickness' Value='0'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='6' Padding='{TemplateBinding Padding}'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#34D399'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#059669'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#1E293B'/>
                                <Setter Property='Foreground' Value='#475569'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='SecondaryBtn' TargetType='Button'>
            <Setter Property='Background' Value='#334155'/>
            <Setter Property='Foreground' Value='#E2E8F0'/>
            <Setter Property='FontWeight' Value='SemiBold'/>
            <Setter Property='FontSize' Value='12'/>
            <Setter Property='Padding' Value='11,6'/>
            <Setter Property='BorderThickness' Value='0'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='6' Padding='{TemplateBinding Padding}'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#475569'/>
                            </Trigger>
                            <Trigger Property='IsPressed' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#1E293B'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#1E293B'/>
                                <Setter Property='Foreground' Value='#475569'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>

        <Style x:Key='DangerBtn' TargetType='Button'>
            <Setter Property='Background' Value='#991B1B'/>
            <Setter Property='Foreground' Value='#FEE2E2'/>
            <Setter Property='FontWeight' Value='SemiBold'/>
            <Setter Property='FontSize' Value='12'/>
            <Setter Property='Padding' Value='11,6'/>
            <Setter Property='BorderThickness' Value='0'/>
            <Setter Property='Cursor' Value='Hand'/>
            <Setter Property='Template'>
                <Setter.Value>
                    <ControlTemplate TargetType='Button'>
                        <Border x:Name='bd' Background='{TemplateBinding Background}' CornerRadius='6' Padding='{TemplateBinding Padding}'>
                            <ContentPresenter HorizontalAlignment='Center' VerticalAlignment='Center'/>
                        </Border>
                        <ControlTemplate.Triggers>
                            <Trigger Property='IsMouseOver' Value='True'>
                                <Setter TargetName='bd' Property='Background' Value='#DC2626'/>
                            </Trigger>
                            <Trigger Property='IsEnabled' Value='False'>
                                <Setter TargetName='bd' Property='Background' Value='#1E293B'/>
                                <Setter Property='Foreground' Value='#475569'/>
                            </Trigger>
                        </ControlTemplate.Triggers>
                    </ControlTemplate>
                </Setter.Value>
            </Setter>
        </Style>
    </Window.Resources>

    <Grid>
        <Grid.RowDefinitions>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='Auto'/>
            <RowDefinition Height='*'/>
            <RowDefinition Height='Auto'/>
        </Grid.RowDefinitions>

        <Border Grid.Row='0' Background='#162033' BorderBrush='#263449' BorderThickness='0,0,0,1' Padding='22,16'>
            <Grid>
                <Grid.ColumnDefinitions>
                    <ColumnDefinition Width='*'/>
                    <ColumnDefinition Width='Auto'/>
                </Grid.ColumnDefinitions>
                <StackPanel Grid.Column='0' Orientation='Horizontal' VerticalAlignment='Center'>
                    <Image x:Name='ImgHeaderIcon' Width='38' Height='38' Margin='0,0,12,0' VerticalAlignment='Center' RenderOptions.BitmapScalingMode='HighQuality' Visibility='Collapsed'/>
                    <Border x:Name='FallbackHeaderBar' Width='10' Height='28' CornerRadius='4' Background='#3B82F6' Margin='0,0,12,0'/>
                    <StackPanel>
                        <TextBlock Text='Smart Games Collection' FontSize='22' FontWeight='Bold' Foreground='#F8FAFC'/>
                        <TextBlock Text='Modern 64-bit Windows Recompiler &amp; Game Launcher' FontSize='12.5' Foreground='#94A3B8' Margin='0,1,0,0'/>
                    </StackPanel>
                </StackPanel>

                <StackPanel Grid.Column='1' Orientation='Horizontal' VerticalAlignment='Center'>
                    <Border Background='#1E293B' BorderBrush='#334155' BorderThickness='1' CornerRadius='14' Padding='11,5' Margin='0,0,8,0'>
                        <StackPanel Orientation='Horizontal'>
                            <Ellipse x:Name='DotPython' Width='8' Height='8' Fill='#10B981' Margin='0,0,7,0' VerticalAlignment='Center'/>
                            <TextBlock x:Name='TxtPython' Text='Python 3' FontSize='12' FontWeight='SemiBold' Foreground='#E2E8F0'/>
                        </StackPanel>
                    </Border>
                    <Border Background='#1E293B' BorderBrush='#334155' BorderThickness='1' CornerRadius='14' Padding='11,5' Margin='0,0,10,0'>
                        <StackPanel Orientation='Horizontal'>
                            <Ellipse x:Name='DotClang' Width='8' Height='8' Fill='#10B981' Margin='0,0,7,0' VerticalAlignment='Center'/>
                            <TextBlock x:Name='TxtClang' Text='Clang' FontSize='12' FontWeight='SemiBold' Foreground='#E2E8F0'/>
                        </StackPanel>
                    </Border>
                    <Button x:Name='BtnInstallTools' Content='Install Tools (winget)' Style='{StaticResource PrimaryBtn}' Margin='0,0,8,0' Visibility='Collapsed'/>
                    <Button x:Name='BtnRefresh' Content='Refresh' Style='{StaticResource SecondaryBtn}'/>
                </StackPanel>
            </Grid>
        </Border>

        <Border Grid.Row='1' Background='#131C2E' BorderBrush='#263449' BorderThickness='0,0,0,1' Padding='22,10'>
            <Grid>
                <Grid.ColumnDefinitions>
                    <ColumnDefinition Width='*'/>
                    <ColumnDefinition Width='Auto'/>
                </Grid.ColumnDefinitions>

                <StackPanel Grid.Column='0' Orientation='Horizontal' VerticalAlignment='Center'>
                    <Button x:Name='BtnAddIso' Content='+ Add .ISO Dump' Style='{StaticResource PrimaryBtn}' Margin='0,0,8,0'/>
                    <Button x:Name='BtnAddFolder' Content='+ Add Folder / CD-ROM' Style='{StaticResource SecondaryBtn}' Margin='0,0,8,0'/>
                    <Button x:Name='BtnScanDrives' Content='Scan Drives &amp; Dumps' Style='{StaticResource SecondaryBtn}' Margin='0,0,8,0'/>
                    <Button x:Name='BtnBuildAll' Content='Recompile All' Style='{StaticResource SecondaryBtn}'/>
                </StackPanel>

                <StackPanel Grid.Column='1' Orientation='Horizontal' VerticalAlignment='Center'>
                    <Button x:Name='BtnOutDir' Content='Output: dist' Style='{StaticResource SecondaryBtn}' Margin='0,0,6,0'/>
                    <Button x:Name='BtnOpenDist' Content='Open Output' Style='{StaticResource SecondaryBtn}'/>
                </StackPanel>
            </Grid>
        </Border>

        <ScrollViewer Grid.Row='2' VerticalScrollBarVisibility='Auto' Padding='22,14,22,10'>
            <StackPanel>
                <Border x:Name='DropBanner' Background='#17243D' BorderBrush='#334155' BorderThickness='1' CornerRadius='8' Padding='14,8' Margin='0,0,0,12'>
                    <Grid>
                        <Grid.ColumnDefinitions>
                            <ColumnDefinition Width='Auto'/>
                            <ColumnDefinition Width='*'/>
                            <ColumnDefinition Width='Auto'/>
                        </Grid.ColumnDefinitions>
                        <StackPanel Grid.Column='0' Orientation='Horizontal' VerticalAlignment='Center'>
                            <TextBlock Text='Launch Options:' Foreground='#94A3B8' FontSize='12' FontWeight='SemiBold' VerticalAlignment='Center' Margin='0,0,10,0'/>
                            <CheckBox x:Name='ChkHiResFonts' Content='Hi-Res Fonts' Foreground='#E2E8F0' FontSize='12' VerticalAlignment='Center' Margin='0,0,14,0' ToolTip='Render in-game text with native ClearType vector fonts (--hires-fonts)'/>
                            <CheckBox x:Name='ChkMuted' Content='Launch Muted' Foreground='#E2E8F0' FontSize='12' VerticalAlignment='Center' Margin='0,0,16,0'/>
                        </StackPanel>
                        <TextBlock x:Name='TxtBanner' Grid.Column='1' Text='Tip: Drag &amp; drop any .iso or dump folder onto this window.'
                                   Foreground='#64748B' FontSize='12' VerticalAlignment='Center' HorizontalAlignment='Center' TextTrimming='CharacterEllipsis'/>
                        <TextBlock x:Name='TxtReadyCount' Grid.Column='2' Text='0 / 5 Ready to Play' Foreground='#38BDF8' FontWeight='SemiBold' FontSize='12.5' VerticalAlignment='Center' Margin='12,0,0,0'/>
                    </Grid>
                </Border>
                <StackPanel x:Name='GameCardsPanel'/>
            </StackPanel>
        </ScrollViewer>

        <Border Grid.Row='3' Background='#111827' BorderBrush='#263449' BorderThickness='0,1,0,0'>
            <StackPanel>
                <Grid Margin='20,9'>
                    <Grid.ColumnDefinitions>
                        <ColumnDefinition Width='*'/>
                        <ColumnDefinition Width='220'/>
                        <ColumnDefinition Width='Auto'/>
                    </Grid.ColumnDefinitions>
                    <TextBlock x:Name='TxtStatus' Grid.Column='0' Text='Ready.' Foreground='#CBD5E1' FontSize='12.5' VerticalAlignment='Center' TextTrimming='CharacterEllipsis'/>
                    <ProgressBar x:Name='BuildProgress' Grid.Column='1' Height='10' Margin='12,0' Visibility='Collapsed' Background='#1E293B' Foreground='#3B82F6' BorderThickness='0'/>
                    <StackPanel Grid.Column='2' Orientation='Horizontal'>
                        <Button x:Name='BtnCancelBuild' Content='Cancel Build' Style='{StaticResource DangerBtn}' Margin='0,0,8,0' Visibility='Collapsed'/>
                        <Button x:Name='BtnToggleLog' Content='Show Build Log' Style='{StaticResource SecondaryBtn}'/>
                    </StackPanel>
                </Grid>

                <Border x:Name='LogPanel' Visibility='Collapsed' Background='#0B1120' BorderBrush='#1E293B' BorderThickness='0,1,0,0' Height='185'>
                    <Grid>
                        <TextBox x:Name='TxtLog' IsReadOnly='True' VerticalScrollBarVisibility='Auto' HorizontalScrollBarVisibility='Auto'
                                 Background='Transparent' Foreground='#A7F3D0' BorderThickness='0' Padding='14,10'
                                 FontFamily='Consolas' FontSize='11.5' TextWrapping='NoWrap'/>
                        <Button x:Name='BtnClearLog' Content='Clear' Style='{StaticResource SecondaryBtn}'
                                HorizontalAlignment='Right' VerticalAlignment='Top' Margin='0,8,22,0' Padding='8,3' FontSize='11'/>
                    </Grid>
                </Border>
            </StackPanel>
        </Border>
    </Grid>
</Window>";

        public void Run(Application app) {
            _window = (Window)XamlReader.Parse(WindowXaml);

            _imgHeaderIcon     = (System.Windows.Controls.Image)_window.FindName("ImgHeaderIcon");
            _fallbackHeaderBar = (Border)_window.FindName("FallbackHeaderBar");
            ApplyAppIcon();

            _dotPython       = (Ellipse)_window.FindName("DotPython");
            _txtPython       = (TextBlock)_window.FindName("TxtPython");
            _dotClang        = (Ellipse)_window.FindName("DotClang");
            _txtClang        = (TextBlock)_window.FindName("TxtClang");
            _btnInstallTools = (Button)_window.FindName("BtnInstallTools");
            _btnRefresh      = (Button)_window.FindName("BtnRefresh");
            _btnAddIso       = (Button)_window.FindName("BtnAddIso");
            _btnAddFolder    = (Button)_window.FindName("BtnAddFolder");
            _btnScanDrives   = (Button)_window.FindName("BtnScanDrives");
            _btnBuildAll     = (Button)_window.FindName("BtnBuildAll");
            _chkMuted        = (CheckBox)_window.FindName("ChkMuted");
            _chkHiResFonts   = (CheckBox)_window.FindName("ChkHiResFonts");
            _btnOutDir       = (Button)_window.FindName("BtnOutDir");
            _btnOpenDist     = (Button)_window.FindName("BtnOpenDist");
            _dropBanner      = (Border)_window.FindName("DropBanner");
            _txtBanner       = (TextBlock)_window.FindName("TxtBanner");
            _txtReadyCount   = (TextBlock)_window.FindName("TxtReadyCount");
            _gameCardsPanel  = (StackPanel)_window.FindName("GameCardsPanel");
            _txtStatus       = (TextBlock)_window.FindName("TxtStatus");
            _buildProgress   = (ProgressBar)_window.FindName("BuildProgress");
            _btnCancelBuild  = (Button)_window.FindName("BtnCancelBuild");
            _btnToggleLog    = (Button)_window.FindName("BtnToggleLog");
            _logPanel        = (Border)_window.FindName("LogPanel");
            _txtLog          = (TextBox)_window.FindName("TxtLog");
            _btnClearLog     = (Button)_window.FindName("BtnClearLog");

            _chkMuted.IsChecked = _config.StartMuted;
            _chkHiResFonts.IsChecked = _config.HiResFonts;
            if (_config.LogExpanded) {
                _logPanel.Visibility = Visibility.Visible;
                _btnToggleLog.Content = "Hide Build Log";
            }

            WireEvents();
            UpdatePrereqUI();
            RebuildGameCards();

            _pollTimer = new DispatcherTimer();
            _pollTimer.Interval = TimeSpan.FromMilliseconds(80);
            _pollTimer.Tick += OnPollTimerTick;
            _pollTimer.Start();

            if (!string.IsNullOrEmpty(_screenshotOut)) {
                _window.ContentRendered += delegate(object s, EventArgs e) {
                    DispatcherTimer cap = new DispatcherTimer();
                    cap.Interval = TimeSpan.FromMilliseconds(350);
                    cap.Tick += delegate(object ts, EventArgs te) {
                        ((DispatcherTimer)ts).Stop();
                        CaptureScreenshot(_screenshotOut);
                        _window.Close();
                    };
                    cap.Start();
                };
            }

            app.Run(_window);
        }

        private void ApplyAppIcon() {
            try {
                BitmapSource appBmp = null;
                string icoFile = System.IO.Path.Combine(_rootDir, @"src\launcher\launcher.ico");
                if (File.Exists(icoFile)) {
                    using (FileStream fs = File.OpenRead(icoFile)) {
                        IconBitmapDecoder dec = new IconBitmapDecoder(fs, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
                        BitmapFrame best = null;
                        foreach (BitmapFrame f in dec.Frames) {
                            if (best == null || f.PixelWidth > best.PixelWidth) best = f;
                        }
                        if (best != null) {
                            best.Freeze();
                            appBmp = best;
                        }
                    }
                }
                if (appBmp == null) {
                    string exeSelf = Process.GetCurrentProcess().MainModule.FileName;
                    appBmp = NativeIconHelper.LoadIconFromFile(exeSelf);
                }
                if (appBmp != null) {
                    _window.Icon = appBmp;
                    _imgHeaderIcon.Source = appBmp;
                    _imgHeaderIcon.Visibility = Visibility.Visible;
                    _fallbackHeaderBar.Visibility = Visibility.Collapsed;
                }
            } catch { }
        }

        private void CaptureScreenshot(string outPath) {
            try {
                FrameworkElement root = _window.Content as FrameworkElement;
                if (root == null) return;
                int w = Math.Max(100, (int)Math.Ceiling(root.ActualWidth));
                int h = Math.Max(100, (int)Math.Ceiling(root.ActualHeight));
                RenderTargetBitmap rtb = new RenderTargetBitmap(w, h, 96, 96, PixelFormats.Pbgra32);
                rtb.Render(root);
                PngBitmapEncoder enc = new PngBitmapEncoder();
                enc.Frames.Add(BitmapFrame.Create(rtb));
                string dir = System.IO.Path.GetDirectoryName(outPath);
                if (!string.IsNullOrEmpty(dir) && !Directory.Exists(dir)) Directory.CreateDirectory(dir);
                using (FileStream fs = File.Open(outPath, FileMode.Create)) {
                    enc.Save(fs);
                }
            } catch { }
        }

        private void WireEvents() {
            _btnRefresh.Click += delegate {
                UpdatePrereqUI();
                RebuildGameCards();
                _txtStatus.Text = "Refreshed tool status and game library.";
            };

            _btnInstallTools.Click += delegate {
                List<string> cmds = new List<string>();
                if (!_prereqs.HasPython) cmds.Add("winget install --id Python.Python.3.12 --accept-package-agreements --accept-source-agreements");
                if (!_prereqs.HasClang)  cmds.Add("winget install --id MartinStorsjo.LLVM-MinGW.UCRT --accept-package-agreements --accept-source-agreements");
                if (cmds.Count == 0) { UpdatePrereqUI(); return; }
                string joined = string.Join("; ", cmds.ToArray()) +
                    "; Write-Host ''; Write-Host 'Done! Close this window and click Refresh in Smart Games Launcher.' -ForegroundColor Green; Read-Host 'Press Enter to close'";
                Process.Start("powershell.exe", "-NoProfile -ExecutionPolicy Bypass -Command \"" + joined.Replace("\"", "\\\"") + "\"");
                _txtStatus.Text = "Opened winget installer window. Click Refresh once installation completes.";
            };

            _btnAddIso.Click += delegate {
                string iso = PickIsoFile("Select Smart Games .ISO Image");
                if (iso != null) HandleImportedPath(iso);
            };

            _btnAddFolder.Click += delegate {
                string dir = PickFolder("Select Smart Games Dump Folder or CD-ROM Drive");
                if (dir != null) HandleImportedPath(dir);
            };

            _btnScanDrives.Click += delegate {
                int found = 0;
                foreach (DriveInfo drv in DriveInfo.GetDrives()) {
                    try {
                        if (drv.DriveType == DriveType.CDRom && drv.IsReady) {
                            string det = DetectGameFromPath(drv.RootDirectory.FullName);
                            if (det != null && det != "auto") {
                                _config.Sources[det] = drv.RootDirectory.FullName;
                                found++;
                            }
                        }
                    } catch { }
                }
                List<string> cands = new List<string>();
                string dumpsDir = System.IO.Path.Combine(_rootDir, "dumps");
                if (Directory.Exists(dumpsDir)) {
                    try { cands.AddRange(Directory.GetFileSystemEntries(dumpsDir)); } catch { }
                }
                foreach (GameSpec g in Games) {
                    foreach (string rel in g.DefaultDirs) {
                        string p = System.IO.Path.Combine(_rootDir, rel);
                        if (Directory.Exists(p) || File.Exists(p)) cands.Add(p);
                    }
                }
                foreach (string c in cands) {
                    string det = DetectGameFromPath(c);
                    if (det != null && det != "auto") {
                        _config.Sources[det] = c;
                        found++;
                    }
                }
                SaveConfig();
                RebuildGameCards();
                _txtStatus.Text = string.Format("Scan complete: detected {0} dump source(s).", found);
            };

            _btnBuildAll.Click += delegate {
                int outdatedCount = 0;
                foreach (GameSpec g in Games) {
                    GameBuildInfo info = FindGameBuildInfo(g);
                    if (!string.IsNullOrEmpty(info.SourcePath) && (!info.IsReady || info.NeedsRebuild)) outdatedCount++;
                }
                int queued = 0;
                foreach (GameSpec g in Games) {
                    GameBuildInfo info = FindGameBuildInfo(g);
                    if (string.IsNullOrEmpty(info.SourcePath)) continue;
                    if (outdatedCount > 0 && info.IsReady && !info.NeedsRebuild) continue;
                    EnqueueRecompile(g.Id, info.SourcePath, g.Title);
                    queued++;
                }
                if (queued == 0) {
                    MessageBox.Show(_window,
                        "No game dumps were found yet.\n\nAdd a .iso image, drop a folder onto this window, or place dumps in .\\dumps\\ first.",
                        "No Dumps Found", MessageBoxButton.OK, MessageBoxImage.Information);
                }
            };

            _chkMuted.Click += delegate {
                _config.StartMuted = (_chkMuted.IsChecked == true);
                SaveConfig();
            };

            _chkHiResFonts.Click += delegate {
                _config.HiResFonts = (_chkHiResFonts.IsChecked == true);
                SaveConfig();
            };

            _btnOutDir.Click += delegate {
                string picked = PickFolder("Select Output Folder for Packaged Portable Games");
                if (picked != null) {
                    _config.OutDir = picked;
                    SaveConfig();
                    UpdatePrereqUI();
                    RebuildGameCards();
                    _txtStatus.Text = "Output folder set to: " + picked;
                }
            };

            _btnOpenDist.Click += delegate {
                string od = ResolveOutDir();
                if (!Directory.Exists(od)) Directory.CreateDirectory(od);
                Process.Start("explorer.exe", "\"" + od + "\"");
            };

            _btnToggleLog.Click += delegate {
                SetLogVisible(_logPanel.Visibility != Visibility.Visible);
            };

            _btnClearLog.Click += delegate {
                _txtLog.Clear();
            };

            _btnCancelBuild.Click += delegate {
                _buildQueue.Clear();
                _runner.Cancel();
                AppendLog("[LAUNCHER] Build cancelled by user.");
                _txtStatus.Text = "Build cancelled.";
                _activeJob = null;
                _buildProgress.Visibility = Visibility.Collapsed;
                _buildProgress.IsIndeterminate = false;
                _btnCancelBuild.Visibility = Visibility.Collapsed;
                RebuildGameCards();
            };

            _window.DragEnter += delegate(object s, DragEventArgs e) {
                if (e.Data.GetDataPresent(DataFormats.FileDrop)) {
                    e.Effects = DragDropEffects.Copy;
                    _dropBanner.BorderBrush = BrushFromHex("#3B82F6");
                    _dropBanner.Background = BrushFromHex("#1E3A5F");
                } else {
                    e.Effects = DragDropEffects.None;
                }
                e.Handled = true;
            };

            _window.DragLeave += delegate {
                _dropBanner.BorderBrush = BrushFromHex("#334155");
                _dropBanner.Background = BrushFromHex("#17243D");
            };

            _window.Drop += delegate(object s, DragEventArgs e) {
                _dropBanner.BorderBrush = BrushFromHex("#334155");
                _dropBanner.Background = BrushFromHex("#17243D");
                if (e.Data.GetDataPresent(DataFormats.FileDrop)) {
                    string[] files = (string[])e.Data.GetData(DataFormats.FileDrop);
                    if (files != null) {
                        foreach (string f in files) HandleImportedPath(f);
                    }
                }
            };

            _window.Closing += delegate {
                if (_pollTimer != null) _pollTimer.Stop();
                if (_runner.IsRunning) _runner.Cancel();
            };
        }

        private void OnPollTimerTick(object sender, EventArgs e) {
            List<string> lines = _runner.DrainLines();
            if (lines.Count > 0) {
                StringBuilder sb = new StringBuilder();
                foreach (string ln in lines) sb.AppendLine(ln);
                _txtLog.AppendText(sb.ToString());
                _txtLog.ScrollToEnd();
            }
            if (_activeJob != null && _runner.HasExited) {
                int code = _runner.ExitCode;
                BuildJob done = _activeJob;
                _activeJob = null;
                if (code == 0) {
                    AppendLog("[LAUNCHER] SUCCESS: " + done.Label + " is ready to play!");
                    _txtStatus.Text = "Finished building " + done.Label + "!";
                } else if (code != -999) {
                    AppendLog(string.Format("[LAUNCHER] FAILED: {0} exited with code {1}.", done.Label, code));
                    _txtStatus.Text = string.Format("Build failed for {0} (exit code {1}). See build log.", done.Label, code);
                }
                StartNextQueuedBuild();
            }
        }

        private void AppendLog(string line) {
            _txtLog.AppendText(line + Environment.NewLine);
            _txtLog.ScrollToEnd();
        }

        private void SetLogVisible(bool visible) {
            _config.LogExpanded = visible;
            SaveConfig();
            _logPanel.Visibility = visible ? Visibility.Visible : Visibility.Collapsed;
            _btnToggleLog.Content = visible ? "Hide Build Log" : "Show Build Log";
        }

        private string PickIsoFile(string title) {
            OpenFileDialog dlg = new OpenFileDialog();
            dlg.Title = title;
            dlg.Filter = "ISO Disc Images (*.iso)|*.iso|All Files (*.*)|*.*";
            return (dlg.ShowDialog(_window) == true) ? dlg.FileName : null;
        }

        private static string PickFolder(string description) {
            using (WinForms.FolderBrowserDialog dlg = new WinForms.FolderBrowserDialog()) {
                dlg.Description = description;
                dlg.ShowNewFolderButton = false;
                return (dlg.ShowDialog() == WinForms.DialogResult.OK) ? dlg.SelectedPath : null;
            }
        }

        private void UpdatePrereqUI() {
            _prereqs = CheckPrerequisites();
            if (_prereqs.HasPython) {
                _dotPython.Fill = BrushFromHex("#10B981");
                _txtPython.Text = "Python 3 OK";
                _txtPython.ToolTip = _prereqs.PythonVer;
            } else {
                _dotPython.Fill = BrushFromHex("#EF4444");
                _txtPython.Text = "Python Missing";
                _txtPython.ToolTip = "Install via winget install Python.Python.3.12";
            }

            if (_prereqs.HasClang) {
                _dotClang.Fill = BrushFromHex("#10B981");
                _txtClang.Text = "Clang OK";
                _txtClang.ToolTip = _prereqs.ClangVer;
            } else {
                _dotClang.Fill = BrushFromHex("#EF4444");
                _txtClang.Text = "Clang Missing";
                _txtClang.ToolTip = "Install via winget install MartinStorsjo.LLVM-MinGW.UCRT";
            }

            _btnInstallTools.Visibility = (_prereqs.HasPython && _prereqs.HasClang)
                ? Visibility.Collapsed : Visibility.Visible;

            string odDisplay = _config.OutDir ?? "dist";
            if (odDisplay.Length > 24) odDisplay = "..." + odDisplay.Substring(odDisplay.Length - 21);
            _btnOutDir.Content = "Output: " + odDisplay;
            _btnOutDir.ToolTip = "Portable output folder: " + ResolveOutDir() + "\nClick to change.";
        }

        private void EnqueueRecompile(string gameId, string sourcePath, string label) {
            if (!_prereqs.HasPython || !_prereqs.HasClang) {
                List<string> missing = new List<string>();
                if (!_prereqs.HasPython) missing.Add("Python 3");
                if (!_prereqs.HasClang)  missing.Add("LLVM-MinGW Clang");
                MessageBox.Show(_window,
                    "Missing required build tool(s): " + string.Join(" and ", missing.ToArray()) +
                    ".\n\nClick 'Install Tools (winget)' in the top bar to install them automatically, then retry.",
                    "Prerequisites Needed", MessageBoxButton.OK, MessageBoxImage.Warning);
                return;
            }
            if (string.IsNullOrEmpty(sourcePath) || (!Directory.Exists(sourcePath) && !File.Exists(sourcePath))) {
                MessageBox.Show(_window, "Source path does not exist:\n" + sourcePath,
                    "Invalid Source", MessageBoxButton.OK, MessageBoxImage.Warning);
                return;
            }
            if (gameId != "auto") {
                _config.Sources[gameId] = sourcePath;
                SaveConfig();
            }
            _buildQueue.Enqueue(new BuildJob { GameId = gameId, Source = sourcePath, Label = label });
            StartNextQueuedBuild();
        }

        private void StartNextQueuedBuild() {
            if (_runner.IsRunning) return;
            if (_buildQueue.Count == 0) {
                _activeJob = null;
                _buildProgress.Visibility = Visibility.Collapsed;
                _buildProgress.IsIndeterminate = false;
                _btnCancelBuild.Visibility = Visibility.Collapsed;
                RebuildGameCards();
                return;
            }

            BuildJob job = _buildQueue.Dequeue();
            _activeJob = job;
            string outDir = ResolveOutDir();
            string recompPs1 = System.IO.Path.Combine(_rootDir, "recomp.ps1");
            if (!File.Exists(recompPs1)) {
                AppendLog("[ERROR] Could not locate recomp.ps1 at: " + recompPs1);
                _txtStatus.Text = "Missing recomp.ps1 in workspace root.";
                _activeJob = null;
                StartNextQueuedBuild();
                return;
            }

            string args = string.Format("-NoProfile -ExecutionPolicy Bypass -File \"{0}\" -Game {1} -Source \"{2}\" -OutDir \"{3}\"",
                recompPs1, job.GameId, job.Source, outDir);

            SetLogVisible(true);
            _buildProgress.Visibility = Visibility.Visible;
            _buildProgress.IsIndeterminate = true;
            _btnCancelBuild.Visibility = Visibility.Visible;
            _txtStatus.Text = "Recompiling " + job.Label + " from " + job.Source + "...";

            AppendLog("");
            AppendLog("============================================================");
            AppendLog("[LAUNCHER] Starting recomp: " + job.Label);
            AppendLog("[LAUNCHER] Source : " + job.Source);
            AppendLog("[LAUNCHER] OutDir : " + outDir);
            AppendLog("============================================================");

            try {
                _runner.Start("powershell.exe", args, _rootDir);
            } catch (Exception ex) {
                AppendLog("[ERROR] Failed to launch recomp.ps1: " + ex.Message);
                _txtStatus.Text = "Failed to start build for " + job.Label + ".";
                _activeJob = null;
                StartNextQueuedBuild();
            }
            RebuildGameCards();
        }

        private void LaunchGame(GameSpec game, GameBuildInfo info) {
            if (!info.IsReady || string.IsNullOrEmpty(info.ExePath) || !File.Exists(info.ExePath)) {
                _txtStatus.Text = game.Title + " is not built yet.";
                return;
            }
            try {
                ProcessStartInfo psi = new ProcessStartInfo();
                psi.FileName = info.ExePath;
                psi.WorkingDirectory = info.FolderPath;
                List<string> launchArgs = new List<string>();
                if (_chkMuted.IsChecked == true) launchArgs.Add("--mute");
                if (_chkHiResFonts.IsChecked == true) launchArgs.Add("--hires-fonts");
                if (launchArgs.Count > 0) psi.Arguments = string.Join(" ", launchArgs.ToArray());
                psi.UseShellExecute = true;
                Process.Start(psi);
                _txtStatus.Text = "Launched " + game.Title + ".";
            } catch (Exception ex) {
                MessageBox.Show(_window, "Could not launch " + game.Title + ":\n" + ex.Message,
                    "Launch Error", MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }

        private void HandleImportedPath(string path) {
            if (string.IsNullOrEmpty(path) || (!Directory.Exists(path) && !File.Exists(path))) return;
            string det = DetectGameFromPath(path);
            if (det == null) {
                MessageBox.Show(_window,
                    "Could not automatically identify a Smart Games title in:\n" + path +
                    "\n\nExpected an .iso image or folder containing SGC1.EXE, Sgpc2.exe, sgpc3.exe, SGWP1.EXE, or SGSJ.EXE.",
                    "Unrecognized Dump", MessageBoxButton.OK, MessageBoxImage.Information);
                return;
            }
            string label = "Auto-detected Smart Games Dump";
            foreach (GameSpec g in Games) {
                if (g.Id == det) { label = g.Title; break; }
            }
            MessageBoxResult ans = MessageBox.Show(_window,
                "Detected: " + label + "\nSource: " + path + "\n\nStart recompiling and packaging now?",
                "Recompile Game", MessageBoxButton.YesNo, MessageBoxImage.Question);
            if (ans == MessageBoxResult.Yes) {
                EnqueueRecompile(det, path, label);
            } else if (det != "auto") {
                _config.Sources[det] = path;
                SaveConfig();
                _txtStatus.Text = "Saved source for " + label + ": " + path;
                RebuildGameCards();
            }
        }

        private void RebuildGameCards() {
            _gameCardsPanel.Children.Clear();
            int readyCount = 0;
            int outdatedCount = 0;
            bool isBusy = _runner.IsRunning;

            foreach (GameSpec game in Games) {
                GameSpec g = game;
                GameBuildInfo info = FindGameBuildInfo(g);
                if (info.IsReady) readyCount++;
                if (info.NeedsRebuild) outdatedCount++;

                Border card = new Border();
                card.Background = BrushFromHex("#172033");
                card.BorderBrush = BrushFromHex(info.NeedsRebuild ? "#92400E" : (info.IsReady ? "#1E3A5F" : "#263449"));
                card.BorderThickness = new Thickness(1);
                card.CornerRadius = new CornerRadius(10);
                card.Padding = new Thickness(16, 11, 16, 11);
                card.Margin = new Thickness(0, 0, 0, 9);

                Grid grid = new Grid();
                grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
                grid.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });

                // Col 0: Icon tile
                Border iconBox = new Border();
                iconBox.Width = 50;
                iconBox.Height = 50;
                iconBox.CornerRadius = new CornerRadius(10);
                iconBox.Background = BrushFromHex("#0F172A");
                iconBox.BorderBrush = BrushFromHex(g.AccentHex);
                iconBox.BorderThickness = new Thickness(1.5);
                iconBox.Margin = new Thickness(0, 0, 16, 0);
                iconBox.VerticalAlignment = VerticalAlignment.Center;

                BitmapSource bmp = !string.IsNullOrEmpty(info.IconPath)
                    ? NativeIconHelper.LoadIconFromFile(info.IconPath) : null;
                if (bmp != null) {
                    System.Windows.Controls.Image img = new System.Windows.Controls.Image();
                    img.Source = bmp;
                    img.Width = 34;
                    img.Height = 34;
                    RenderOptions.SetBitmapScalingMode(img, BitmapScalingMode.HighQuality);
                    iconBox.Child = img;
                } else {
                    TextBlock tbTag = new TextBlock();
                    tbTag.Text = g.ShortTag;
                    tbTag.Foreground = BrushFromHex(g.AccentHex);
                    tbTag.FontSize = 18;
                    tbTag.FontWeight = FontWeights.Bold;
                    tbTag.HorizontalAlignment = HorizontalAlignment.Center;
                    tbTag.VerticalAlignment = VerticalAlignment.Center;
                    iconBox.Child = tbTag;
                }
                Grid.SetColumn(iconBox, 0);
                grid.Children.Add(iconBox);

                // Col 1: Metadata
                StackPanel mid = new StackPanel();
                mid.VerticalAlignment = VerticalAlignment.Center;
                mid.Margin = new Thickness(0, 0, 14, 0);

                StackPanel titleRow = new StackPanel();
                titleRow.Orientation = Orientation.Horizontal;
                titleRow.VerticalAlignment = VerticalAlignment.Center;

                TextBlock tbTitle = new TextBlock();
                tbTitle.Text = g.Title;
                tbTitle.FontSize = 16;
                tbTitle.FontWeight = FontWeights.Bold;
                tbTitle.Foreground = BrushFromHex("#F8FAFC");
                tbTitle.VerticalAlignment = VerticalAlignment.Center;
                titleRow.Children.Add(tbTitle);

                Border archPill = new Border();
                archPill.Background = BrushFromHex("#0F172A");
                archPill.CornerRadius = new CornerRadius(4);
                archPill.Padding = new Thickness(7, 2, 7, 2);
                archPill.Margin = new Thickness(10, 0, 0, 0);
                archPill.VerticalAlignment = VerticalAlignment.Center;
                archPill.Child = new TextBlock {
                    Text = g.Year + "  |  " + g.Arch,
                    FontSize = 10.5,
                    Foreground = BrushFromHex("#94A3B8")
                };
                titleRow.Children.Add(archPill);

                Border stPill = new Border();
                stPill.CornerRadius = new CornerRadius(10);
                stPill.Padding = new Thickness(9, 2, 9, 2);
                stPill.Margin = new Thickness(8, 0, 0, 0);
                stPill.VerticalAlignment = VerticalAlignment.Center;
                TextBlock tbSt = new TextBlock { FontSize = 11, FontWeight = FontWeights.SemiBold };
                if (_activeJob != null && _activeJob.GameId == g.Id) {
                    stPill.Background = BrushFromHex("#1E3A8A");
                    tbSt.Foreground = BrushFromHex("#93C5FD");
                    tbSt.Text = "Recompiling...";
                } else if (info.IsReady && info.NeedsRebuild) {
                    stPill.Background = BrushFromHex("#78350F");
                    tbSt.Foreground = BrushFromHex("#FDE68A");
                    tbSt.Text = "Rebuild Needed";
                    stPill.ToolTip = "Source updated (" + info.ChangedSourceFile + ") since last build. Click Rebuild to update.";
                } else if (info.IsReady) {
                    stPill.Background = BrushFromHex("#064E3B");
                    tbSt.Foreground = BrushFromHex("#6EE7B7");
                    tbSt.Text = "Ready to Play";
                } else if (!string.IsNullOrEmpty(info.SourcePath)) {
                    stPill.Background = BrushFromHex("#1E3A5F");
                    tbSt.Foreground = BrushFromHex("#7DD3FC");
                    tbSt.Text = "Dump Found";
                } else {
                    stPill.Background = BrushFromHex("#292524");
                    tbSt.Foreground = BrushFromHex("#A8A29E");
                    tbSt.Text = "Setup Needed";
                }
                stPill.Child = tbSt;
                titleRow.Children.Add(stPill);
                mid.Children.Add(titleRow);

                TextBlock tbSub = new TextBlock();
                tbSub.Text = g.Subtitle;
                tbSub.FontSize = 12;
                tbSub.Foreground = BrushFromHex("#94A3B8");
                tbSub.Margin = new Thickness(0, 3, 0, 0);
                tbSub.TextTrimming = TextTrimming.CharacterEllipsis;
                mid.Children.Add(tbSub);

                TextBlock tbSrc = new TextBlock();
                tbSrc.FontSize = 11.5;
                tbSrc.Margin = new Thickness(0, 4, 0, 0);
                tbSrc.TextTrimming = TextTrimming.CharacterEllipsis;
                if (!string.IsNullOrEmpty(info.SourcePath)) {
                    tbSrc.Text = "Dump: " + info.SourcePath;
                    tbSrc.Foreground = BrushFromHex("#64748B");
                    tbSrc.ToolTip = info.SourcePath;
                } else {
                    tbSrc.Text = "Dump: Not configured (browse for .iso, folder, or CD-ROM drive)";
                    tbSrc.Foreground = BrushFromHex("#475569");
                }
                mid.Children.Add(tbSrc);

                Grid.SetColumn(mid, 1);
                grid.Children.Add(mid);

                // Col 2: Action buttons
                StackPanel btns = new StackPanel();
                btns.Orientation = Orientation.Horizontal;
                btns.VerticalAlignment = VerticalAlignment.Center;

                Button btnPlay = new Button();
                btnPlay.Content = "Play";
                btnPlay.Style = (Style)_window.FindResource("PlayBtn");
                btnPlay.Width = 78;
                btnPlay.Margin = new Thickness(0, 0, 8, 0);
                btnPlay.IsEnabled = info.IsReady;
                btnPlay.Click += delegate { LaunchGame(g, info); };
                btns.Children.Add(btnPlay);

                Button btnBuild = new Button();
                btnBuild.Content = info.IsReady ? "Rebuild" : (!string.IsNullOrEmpty(info.SourcePath) ? "Recompile" : "Setup...");
                bool highlightBuild = info.NeedsRebuild || (!info.IsReady && !string.IsNullOrEmpty(info.SourcePath));
                btnBuild.Style = (Style)_window.FindResource(highlightBuild ? "PrimaryBtn" : "SecondaryBtn");
                btnBuild.MinWidth = 88;
                btnBuild.Margin = new Thickness(0, 0, 8, 0);
                btnBuild.IsEnabled = !isBusy;
                btnBuild.Click += delegate {
                    string src = info.SourcePath;
                    if (string.IsNullOrEmpty(src)) {
                        MessageBoxResult ans = MessageBox.Show(_window,
                            "How would you like to provide your " + g.Title + " dump?\n\n  Yes  = Select a .ISO disc image\n  No   = Select an extracted folder or CD-ROM drive\n  Cancel = Abort",
                            "Setup " + g.Title, MessageBoxButton.YesNoCancel, MessageBoxImage.Question);
                        if (ans == MessageBoxResult.Yes) src = PickIsoFile("Select " + g.Title + " .ISO Image");
                        else if (ans == MessageBoxResult.No) src = PickFolder("Select " + g.Title + " Folder or CD-ROM Drive");
                        else return;
                    }
                    if (!string.IsNullOrEmpty(src)) EnqueueRecompile(g.Id, src, g.Title);
                };
                btns.Children.Add(btnBuild);

                Button btnSrc = new Button();
                btnSrc.Content = "Source";
                btnSrc.Style = (Style)_window.FindResource("SecondaryBtn");
                btnSrc.Margin = new Thickness(0, 0, 8, 0);
                btnSrc.ToolTip = "Choose a different .iso image or dump folder for " + g.Title;
                btnSrc.IsEnabled = !isBusy;
                btnSrc.Click += delegate {
                    MessageBoxResult ans = MessageBox.Show(_window,
                        "Choose dump type for " + g.Title + ":\n\n  Yes  = Browse for .ISO image\n  No   = Browse for folder / CD-ROM drive",
                        "Set Dump Source", MessageBoxButton.YesNoCancel, MessageBoxImage.Question);
                    string picked = null;
                    if (ans == MessageBoxResult.Yes) picked = PickIsoFile("Select " + g.Title + " .ISO Image");
                    else if (ans == MessageBoxResult.No) picked = PickFolder("Select " + g.Title + " Folder or CD-ROM Drive");
                    if (!string.IsNullOrEmpty(picked)) {
                        _config.Sources[g.Id] = picked;
                        SaveConfig();
                        _txtStatus.Text = "Saved source for " + g.Title + ": " + picked;
                        RebuildGameCards();
                    }
                };
                btns.Children.Add(btnSrc);

                Button btnDir = new Button();
                btnDir.Content = "Folder";
                btnDir.Style = (Style)_window.FindResource("SecondaryBtn");
                btnDir.IsEnabled = info.IsReady;
                btnDir.ToolTip = "Open portable game folder in Explorer";
                btnDir.Click += delegate {
                    if (!string.IsNullOrEmpty(info.FolderPath) && Directory.Exists(info.FolderPath)) {
                        Process.Start("explorer.exe", "\"" + info.FolderPath + "\"");
                    }
                };
                btns.Children.Add(btnDir);

                Grid.SetColumn(btns, 2);
                grid.Children.Add(btns);

                card.Child = grid;
                _gameCardsPanel.Children.Add(card);
            }

            if (outdatedCount > 0) {
                _txtReadyCount.Text = string.Format("{0} / {1} Ready  |  {2} Need Rebuild", readyCount, Games.Length, outdatedCount);
                _txtReadyCount.Foreground = BrushFromHex("#FBBF24");
                _btnBuildAll.Content = string.Format("Rebuild Outdated ({0})", outdatedCount);
                _btnBuildAll.Style = (Style)_window.FindResource("PrimaryBtn");
            } else {
                _txtReadyCount.Text = string.Format("{0} / {1} Ready to Play", readyCount, Games.Length);
                _txtReadyCount.Foreground = BrushFromHex("#38BDF8");
                _btnBuildAll.Content = "Recompile All";
                _btnBuildAll.Style = (Style)_window.FindResource("SecondaryBtn");
            }
            _btnBuildAll.IsEnabled = !isBusy;
            _btnAddIso.IsEnabled = !isBusy;
            _btnAddFolder.IsEnabled = !isBusy;
        }
    }
}
