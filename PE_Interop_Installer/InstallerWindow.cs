using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Shapes;
using Forms = System.Windows.Forms;

internal static partial class Program
{
    private static Window CreateWindow()
    {
        using (var stream = Assembly.GetExecutingAssembly().GetManifestResourceStream("PEInterop.Installer.xaml"))
        {
            var view = (Window)XamlReader.Load(stream);
            new InstallerUi(view);
            return view;
        }
    }

    private enum InstallState { Waiting, Installing, Installed, Failed }

    private sealed class InstallCard : INotifyPropertyChanged
    {
        public readonly Target Target;
        public readonly bool Manual;
        private bool selected;
        private InstallState state;
        public event PropertyChangedEventHandler PropertyChanged;

        public InstallCard(Target target, bool manual)
        {
            Target = target;
            Manual = manual;
            selected = manual || target.Recommended;
        }

        public string Title
        {
            get { return Target.Version.StartsWith(Target.App + "-", StringComparison.OrdinalIgnoreCase)
                ? Target.Version : Target.App + " " + Target.Version; }
        }
        public string Abbreviation { get { return Target.App == "3ds Max" ? "MAX" : Target.App == "Blender" ? "BL" : "PE"; } }
        public string Source { get { return System.IO.Path.GetDirectoryName(Target.Exe); } }
        public string Destination { get { return "安装到 " + Target.Destination; } }
        public Visibility RecommendedVisibility { get { return Target.Recommended ? Visibility.Visible : Visibility.Collapsed; } }
        public bool Selected
        {
            get { return selected; }
            set
            {
                if (selected == value) return;
                selected = value;
                Notify("Selected");
                Notify("State");
            }
        }
        public string StateTip { get; private set; }
        public string State
        {
            get
            {
                switch (state)
                {
                    case InstallState.Installing: return "安装中";
                    case InstallState.Installed: return "已安装";
                    case InstallState.Failed: return "待处理";
                    default: return Selected ? "待安装" : "未选中";
                }
            }
        }
        public Brush StateColor
        {
            get
            {
                switch (state)
                {
                    case InstallState.Installing: return InstallerUi.Blue;
                    case InstallState.Installed: return InstallerUi.Green;
                    case InstallState.Failed: return InstallerUi.Red;
                    default: return InstallerUi.Muted;
                }
            }
        }
        public void SetState(InstallState next, string detail = null)
        {
            state = next;
            StateTip = detail;
            Notify("State");
            Notify("StateColor");
            Notify("StateTip");
        }
        private void Notify(string property)
        {
            if (PropertyChanged != null) PropertyChanged(this, new PropertyChangedEventArgs(property));
        }
    }

    private sealed class InstallerUi
    {
        public static readonly Brush Blue = ColorBrush(33, 76, 155);
        public static readonly Brush Green = ColorBrush(36, 119, 82);
        public static readonly Brush Red = ColorBrush(168, 61, 61);
        public static readonly Brush Muted = ColorBrush(88, 103, 122);
        private static readonly string[] Categories = { "全部", "PE", "3ds Max", "Blender" };
        private readonly Window window;
        private readonly List<InstallCard> items = new List<InstallCard>();
        private readonly Dictionary<string, Button> filters = new Dictionary<string, Button>();
        private readonly Button scan, add, install, recommended, toggleLog;
        private readonly ItemsControl cards;
        private readonly ScrollViewer cardScroll;
        private readonly TextBlock status, selection, empty;
        private readonly ProgressBar progress;
        private readonly Ellipse dot;
        private readonly TextBox log;
        private string category = Categories[0];
        private bool busy;

        public InstallerUi(Window window)
        {
            this.window = window;
            scan = Control<Button>("Scan");
            add = Control<Button>("Add");
            install = Control<Button>("Install");
            recommended = Control<Button>("Recommended");
            toggleLog = Control<Button>("ToggleLog");
            cards = Control<ItemsControl>("Cards");
            cardScroll = Control<ScrollViewer>("CardScroll");
            status = Control<TextBlock>("Status");
            selection = Control<TextBlock>("Selection");
            empty = Control<TextBlock>("Empty");
            progress = Control<ProgressBar>("Progress");
            dot = Control<Ellipse>("StatusDot");
            log = Control<TextBox>("Log");
            var filterBar = Control<Panel>("Filters");
            foreach (string name in Categories)
            {
                var button = new Button { Padding = new Thickness(7, 3, 7, 3), FontSize = 11 };
                button.Click += delegate { category = name; ShowCards(); };
                filters.Add(name, button);
                filterBar.Children.Add(button);
            }
            scan.Click += async delegate { await ScanAsync(); };
            add.Click += async delegate { await AddAsync(); };
            install.Click += async delegate { await InstallAsync(); };
            recommended.Click += delegate {
                foreach (var item in items) item.Selected = item.Target.Recommended;
            };
            toggleLog.Click += delegate { SetLogVisible(log.Visibility != Visibility.Visible); };
            window.ContentRendered += FirstScan;
            window.Closing += delegate(object sender, CancelEventArgs e) { e.Cancel = busy; };
            ShowCards();
        }

        private T Control<T>(string name) where T : FrameworkElement { return (T)window.FindName(name); }

        private static Brush ColorBrush(byte red, byte green, byte blue)
        {
            var brush = new SolidColorBrush(Color.FromRgb(red, green, blue));
            brush.Freeze();
            return brush;
        }

        private async void FirstScan(object sender, EventArgs e)
        {
            window.ContentRendered -= FirstScan;
            await ScanAsync();
        }

        private async Task ScanAsync()
        {
            SetBusy(true);
            SetStatus("正在扫描本机软件…", Blue);
            progress.Visibility = Visibility.Visible;
            progress.IsIndeterminate = true;
            try
            {
                var detected = await Task.Run(() => FindTargets());
                var manual = items.Where(item => item.Manual).ToArray();
                items.Clear();
                foreach (var target in detected) AddCard(target, false);
                foreach (var item in manual) AddCard(item.Target, true).Selected = item.Selected;
                ShowCards();
                SetStatus(detected.Count == 0 ? "未扫描到兼容软件" :
                    String.Format("已扫描到 {0} 个环境 · 推荐 {1} 项", detected.Count, detected.Count(item => item.Recommended)), Green);
                AppendLog("扫描完成，找到 " + detected.Count + " 个软件环境。");
            }
            catch (Exception e) { ReportError("扫描失败", e); }
            finally
            {
                progress.IsIndeterminate = false;
                progress.Visibility = Visibility.Collapsed;
                SetBusy(false);
            }
        }

        private async Task AddAsync()
        {
            string path;
            using (var dialog = new Forms.FolderBrowserDialog {
                Description = "选择包含 PE、3ds Max 或 Blender 主程序 EXE 的文件夹",
                ShowNewFolderButton = false
            })
            {
                if (dialog.ShowDialog(new DialogOwner(window)) != Forms.DialogResult.OK) return;
                path = dialog.SelectedPath;
            }
            SetBusy(true);
            try
            {
                var detected = await Task.Run(() => GetTargets(path).ToArray());
                if (detected.Length == 0)
                {
                    ReportError("无法添加目录", new InvalidOperationException("目录里未发现兼容软件。首次安装 3ds Max 插件前，请先运行一次 3ds Max。"));
                    return;
                }
                foreach (var target in detected) AddCard(target, true).Selected = true;
                category = detected.Select(t => t.App).Distinct().Count() == 1 ? detected[0].App : Categories[0];
                SetStatus("已选中指定目录的软件", Green);
                AppendLog("已核对目录 " + path);
                ShowCards();
            }
            catch (Exception e) { ReportError("无法添加目录", e); }
            finally { SetBusy(false); }
        }

        private InstallCard AddCard(Target target, bool manual)
        {
            var previous = items.FirstOrDefault(item => item.Target.App == target.App &&
                item.Target.Destination.Equals(target.Destination, StringComparison.OrdinalIgnoreCase));
            if (previous != null && (!manual || previous.Target.Exe.Equals(target.Exe, StringComparison.OrdinalIgnoreCase)))
                return previous;
            var card = new InstallCard(target, manual);
            card.PropertyChanged += delegate(object sender, PropertyChangedEventArgs e) {
                if (e.PropertyName == "Selected") UpdateSelection();
            };
            if (previous == null) items.Add(card);
            else items[items.IndexOf(previous)] = card;
            return card;
        }

        private async Task InstallAsync()
        {
            var queue = items.Where(item => item.Selected).ToArray();
            if (queue.Length == 0) return;
            SetBusy(true);
            SetLogVisible(true);
            progress.Visibility = Visibility.Visible;
            progress.Maximum = queue.Length;
            progress.Value = 0;
            int succeeded = 0;
            foreach (var item in queue) item.SetState(InstallState.Waiting);
            AppendLog("开始安装 " + queue.Length + " 项。");
            try
            {
                for (int i = 0; i < queue.Length; i++)
                {
                    var item = queue[i];
                    item.SetState(InstallState.Installing);
                    SetStatus(String.Format("正在安装 {0}/{1} · {2}", i + 1, queue.Length, item.Target.App), Blue);
                    try
                    {
                        string result = await Task.Run(() => Install(item.Target));
                        item.SetState(InstallState.Installed, result);
                        AppendLog(result);
                        succeeded++;
                    }
                    catch (Exception e)
                    {
                        string message = ErrorText(e);
                        item.SetState(InstallState.Failed, message);
                        AppendLog(item.Title + " · " + message);
                    }
                    progress.Value = i + 1;
                }
                int failed = queue.Length - succeeded;
                SetStatus(failed == 0 ? "安装完成 · 成功 " + succeeded + " 项" :
                    String.Format("处理结束 · 成功 {0} 项，待处理 {1} 项", succeeded, failed), failed == 0 ? Green : Red);
                AppendLog(status.Text);
            }
            finally { SetBusy(false); }
        }

        private void ShowCards()
        {
            var visible = items.Where(item => category == Categories[0] || category == item.Target.App).ToArray();
            cards.ItemsSource = visible;
            cardScroll.ScrollToTop();
            empty.Visibility = visible.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
            empty.Text = visible.Length == 0 ? (items.Count == 0
                ? "软件环境会显示在这里，也可以手动添加软件目录。"
                : "这个分类暂无可安装的软件。") : "";
            foreach (var filter in filters)
            {
                int count = filter.Key == Categories[0] ? items.Count : items.Count(item => item.Target.App == filter.Key);
                filter.Value.Content = filter.Key + " " + count;
                filter.Value.Background = filter.Key == category ? Brushes.White : Brushes.Transparent;
                filter.Value.BorderBrush = filter.Key == category ? (Brush)window.Resources["Line"] : Brushes.Transparent;
            }
            UpdateSelection();
        }

        private void SetBusy(bool value)
        {
            busy = value;
            scan.IsEnabled = add.IsEnabled = cards.IsEnabled = Control<Panel>("Filters").IsEnabled = !busy;
            UpdateSelection();
        }

        private void UpdateSelection()
        {
            int count = items.Count(item => item.Selected);
            selection.Text = "已选 " + count + " 项";
            install.Content = count == 0 ? "安装选中项" : "安装选中项 (" + count + ")";
            install.IsEnabled = count > 0 && !busy;
            recommended.IsEnabled = !busy && items.Any(item => item.Target.Recommended);
        }

        private void SetStatus(string message, Brush color)
        {
            status.Text = message;
            status.ToolTip = message;
            dot.Fill = color;
        }

        private void SetLogVisible(bool visible)
        {
            log.Visibility = visible ? Visibility.Visible : Visibility.Collapsed;
            toggleLog.Content = visible ? "收起日志" : "安装日志";
        }

        private void AppendLog(string message)
        {
            log.AppendText(DateTime.Now.ToString("HH:mm:ss") + "  " + message + Environment.NewLine);
            log.ScrollToEnd();
        }

        private static string ErrorText(Exception error)
        {
            return error is UnauthorizedAccessException
                ? "目录写入权限不足。可用管理员身份运行安装器后重试。"
                : error.Message;
        }

        private void ReportError(string title, Exception error)
        {
            SetStatus(title + " · " + ErrorText(error), Red);
            AppendLog(status.Text);
            SetLogVisible(true);
        }
    }

    private sealed class DialogOwner : Forms.IWin32Window
    {
        public DialogOwner(Window window) { Handle = new WindowInteropHelper(window).Handle; }
        public IntPtr Handle { get; private set; }
    }
}
