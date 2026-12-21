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
            selected = target.Recommended && !target.Current && target.Error==null;
            StateTip=target.Error ?? (target.Busy ? "请保存并退出软件。Blender 需关闭所有版本。" :
                target.Current ? "文件与安装包一致。勾选可重新检查或启用插件。" : "自动备份被替换的文件。");
        }

        public string Title
        {
            get { return Target.Version.StartsWith(Target.App + "-", StringComparison.OrdinalIgnoreCase)
                ? Target.Version : Target.App + " " + Target.Version; }
        }
        public string Abbreviation { get { return Target.App == "3ds Max" ? "MAX" : Target.App == "Blender" ? "BL" : "PE"; } }
        public string Source { get { return System.IO.Path.GetDirectoryName(Target.Exe); } }
        public string Destination { get { return "安装到 " + Target.Destination; } }
        public string Tag { get { return Manual ? "手动添加" : "推荐"; } }
        public Brush Badge { get { return Target.App=="PE" ? InstallerUi.Blue : Target.App=="Blender" ? Brushes.Chocolate : Brushes.Teal; } }
        public Visibility RecommendedVisibility { get { return Target.Recommended || Manual ? Visibility.Visible : Visibility.Collapsed; } }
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
                    case InstallState.Installed: return Target.NeedsEnable ? "需手动启用" : "已校验";
                    case InstallState.Failed: return "待处理";
                    default: return Target.Error!=null ? "检查失败" : Target.Busy ? "运行中" :
                        Target.Current ? "文件一致" : Target.Present ? "文件有差异" : "未安装";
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
                    case InstallState.Installed: return Target.NeedsEnable ? Brushes.DarkOrange : InstallerUi.Green;
                    case InstallState.Failed: return InstallerUi.Red;
                    default: return Target.Error!=null ? InstallerUi.Red : Target.Busy ? Brushes.DarkOrange : Target.Current ? InstallerUi.Green : Target.Present ? InstallerUi.Blue : InstallerUi.Muted;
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
        private static readonly string[] Categories = { "常用", "全部", "PE", "3ds Max", "Blender", "已选" };
        private readonly Window window;
        private readonly List<InstallCard> items = new List<InstallCard>();
        private readonly Dictionary<string, Button> filters = new Dictionary<string, Button>();
        private readonly Button scan, add, install, recommended, toggleLog;
        private readonly ItemsControl cards;
        private readonly ScrollViewer cardScroll;
        private readonly TextBlock status, selection, empty;
        private readonly ProgressBar progress;
        private readonly Ellipse dot;
        private readonly TextBox log, search;
        private bool installing, batch;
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
            search=Control<TextBox>("Search");
            search.TextChanged+=delegate {
                Control<TextBlock>("Placeholder").Visibility=search.Text.Length==0 ? Visibility.Visible : Visibility.Collapsed;
                ShowCards();
            };
            search.KeyDown+=async (sender,e)=>{
                if(e.Key==System.Windows.Input.Key.Escape) search.Clear();
                if(e.Key==System.Windows.Input.Key.Enter && !busy && search.Text.Length>0) {
                    e.Handled=true;
                    if(search.Text.Contains(":") || search.Text.Contains("\\") || search.Text.StartsWith("%"))
                        await AddPaths(new[]{search.Text});
                }
            };
            Control<Button>("Clear").Click+=delegate { search.Clear(); search.Focus(); };
            Control<Button>("None").Click+=delegate { SelectGroup(false); };
            Control<Button>("Backups").Click+=delegate { OpenFolder(System.IO.Path.Combine(Local,"PEInteropBackups"),false); };
            Control<Button>("Copy").Click+=delegate {
                try { Clipboard.SetText(log.Text); SetStatus("安装日志已复制",Green); }
                catch(Exception e) { ReportError("复制失败",e); }
            };
            cards.AddHandler(Button.ClickEvent,new RoutedEventHandler((sender,e)=>{
                var button=e.OriginalSource as Button;
                if(button!=null && (string)button.Tag=="Folder")
                    OpenFolder(((InstallCard)button.DataContext).Target.Destination,true);
            }));
            window.PreviewDragOver+=(sender,e)=>{
                if(!e.Data.GetDataPresent(DataFormats.FileDrop)) return;
                e.Effects=busy?DragDropEffects.None:DragDropEffects.Copy; e.Handled=true;
            };
            window.PreviewDrop+=async (sender,e)=>{
                if(busy || !e.Data.GetDataPresent(DataFormats.FileDrop)) return;
                e.Handled=true;
                await AddPaths((string[])e.Data.GetData(DataFormats.FileDrop));
            };
            var filterBar = Control<Panel>("Filters");
            foreach (string name in Categories)
            {
                var button = new Button { Padding = new Thickness(7, 3, 7, 3), FontSize = 11 };
                button.Click += delegate { category = name; search.Clear(); ShowCards(); };
                filters.Add(name, button);
                filterBar.Children.Add(button);
            }
            scan.Click += async delegate { await ScanAsync(); };
            add.Click += async delegate { await AddAsync(); };
            install.Click += async delegate { await InstallAsync(); };
            recommended.Click += delegate {
                SelectGroup(true);
            };
            toggleLog.Click += delegate { SetLogVisible(log.Visibility != Visibility.Visible); };
            window.ContentRendered += FirstScan;
            window.Closing += delegate(object sender, CancelEventArgs e) { e.Cancel = installing; };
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
            SetStatus("正在扫描软件并校验插件文件…", Blue);
            progress.Visibility = Visibility.Visible;
            progress.IsIndeterminate = true;
            try
            {
                var detected = await Task.Run(() => FindTargets());
                var old=items.ToDictionary(i=>i.Target.Key,i=>i.Selected,StringComparer.OrdinalIgnoreCase);
                items.Clear();
                foreach(var target in detected) {
                    var item=AddCard(target,target.Manual);
                    if(old.ContainsKey(target.Key)) item.Selected=old[target.Key];
                    if(target.Error!=null) AppendLog(item.Title+" · "+target.Error);
                }
                ShowCards();
                SetStatus(detected.Count == 0 ? "未扫描到兼容软件" :
                    String.Format("找到 {0} 个环境   ·   {1} 项文件一致   ·   {2} 项运行中", detected.Count, detected.Count(t=>t.Current),detected.Count(t=>t.Busy)), Green);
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
            string input = ChooseSoftwarePath();
            if (input == null) return;
            await AddPaths(new[]{input});
        }

        private void SelectGroup(bool recommendedOnly)
        {
            batch=true;
            foreach(var i in items) i.Selected=recommendedOnly && i.Target.Recommended && !i.Target.Current && i.Target.Error==null;
            batch=false;
            category=recommendedOnly ? "常用" : "全部";
            search.Clear();
            ShowCards();
        }

        private void OpenFolder(string path,bool parent)
        {
            try {
                if(parent) while(!String.IsNullOrEmpty(path) && !Directory.Exists(path)) path=System.IO.Path.GetDirectoryName(path);
                if(!Directory.Exists(path)) { SetStatus("暂无备份，替换旧文件时会自动创建。",Muted); return; }
                System.Diagnostics.Process.Start("explorer.exe","\""+path+"\"");
            } catch(Exception ex) { ReportError("打开目录失败",ex); }
        }

        private async Task AddPaths(string[] inputs)
        {
            SetBusy(true);
            progress.Visibility=Visibility.Visible;
            progress.IsIndeterminate=true;
            SetStatus("正在识别软件目录…",Blue);
            try {
                var errors=new List<string>();
                bool choose=false;
                var found=await Task.Run(()=>{
                    var list=new List<Target>();
                    foreach(var input in inputs) {
                        try {
                            string path=SoftwareDirectory(input);
                            var matches=Probe(path);
                            if(matches.Length==0 && !File.Exists(input.Trim().Trim('"')))
                                {
                                    matches=Directories(path).SelectMany(Probe).ToArray();
                                    if(matches.Length>1) choose=true;
                                }
                            if(matches.Length==0) errors.Add(path+" · 未找到兼容软件。支持 64 位 PE、Max 2023 / 2026（需先启动一次）、Blender 3.3 至 5.x。");
                            else list.AddRange(matches);
                        } catch(Exception ex) { errors.Add(input+" · "+ErrorText(ex)); }
                    }
                    var unique=list.GroupBy(t=>t.Key,StringComparer.OrdinalIgnoreCase).Select(g=>g.First()).ToArray();
                    Inspect(unique);
                    if(unique.Length>0) try {
                        var paths=Saved();
                        foreach(var t in unique) paths.Add(System.IO.Path.GetDirectoryName(t.Exe));
                        WriteAtomically(History,System.Text.Encoding.UTF8.GetBytes(String.Join(Environment.NewLine,paths)));
                    } catch(Exception ex) { errors.Add("未能记住路径 · "+ex.Message); }
                    return unique;
                });
                if(found.Length>0) {
                    foreach(var t in found) {
                        var card=AddCard(t,true);
                        card.Selected=!choose;
                        AppendLog("已添加 "+t.Exe);
                    }
                    category=choose?"常用":"已选"; search.Clear(); ShowCards();
                }
                foreach(var msg in errors) AppendLog(msg);
                if(errors.Count>0) SetLogVisible(true);
                SetStatus("已添加 "+found.Length+" 项"+(errors.Count>0?" · 请查看日志":choose?" · 发现多个版本，请勾选需要的版本":" · 请核对全部已选项"),errors.Count>0?Red:Green);
            } catch(Exception ex) { ReportError("添加失败",ex); }
            finally { progress.IsIndeterminate=false; progress.Visibility=Visibility.Collapsed; SetBusy(false); }
        }

        private string ChooseSoftwarePath()
        {
            var dialog = new Window {
                Owner = window, Title = "添加软件路径", Width = 540, SizeToContent = SizeToContent.Height,
                ResizeMode = ResizeMode.NoResize, WindowStartupLocation = WindowStartupLocation.CenterOwner,
                FontFamily = window.FontFamily
            };
            var layout = new StackPanel { Margin = new Thickness(16) };
            layout.Children.Add(new TextBlock { Text = "粘贴软件安装目录或主程序 EXE 的完整路径。", Margin = new Thickness(0,0,0,8) });
            var input = new TextBox { MinHeight = 26, VerticalContentAlignment = VerticalAlignment.Center };
            layout.Children.Add(input);
            var buttons = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right,
                                           Margin = new Thickness(0,12,0,0) };
            var browse = new Button { Content = "浏览文件夹", MinWidth = 90, Margin = new Thickness(0,0,8,0) };
            var chooseExe=new Button { Content="选择 EXE", MinWidth=90,Margin=new Thickness(0,0,8,0) };
            chooseExe.Click+=delegate {
                var picker=new Microsoft.Win32.OpenFileDialog { Filter="软件主程序|PostEngineer.exe;3dsmax.exe;blender.exe|程序|*.exe" };
                if(picker.ShowDialog(dialog)==true) input.Text=picker.FileName;
            };
            buttons.Children.Add(chooseExe);
            var addPath = new Button { Content = "添加", MinWidth = 72, IsDefault = true, IsEnabled = false, Margin = new Thickness(0,0,8,0) };
            var cancel = new Button { Content = "取消", MinWidth = 72, IsCancel = true };
            browse.Click += delegate {
                using (var picker = new Forms.FolderBrowserDialog { Description = "选择软件安装目录", ShowNewFolderButton = false })
                    if (picker.ShowDialog(new DialogOwner(dialog)) == Forms.DialogResult.OK) input.Text = picker.SelectedPath;
            };
            input.TextChanged += delegate { addPath.IsEnabled = !String.IsNullOrWhiteSpace(input.Text); };
            addPath.Click += delegate { dialog.DialogResult = true; };
            buttons.Children.Add(browse); buttons.Children.Add(addPath); buttons.Children.Add(cancel);
            layout.Children.Add(buttons);
            dialog.Content = layout;
            dialog.Loaded += delegate { input.Focus(); };
            return dialog.ShowDialog() == true ? input.Text : null;
        }

        private InstallCard AddCard(Target target, bool manual)
        {
            var previous = items.FirstOrDefault(item => item.Target.App == target.App &&
                item.Target.Destination.Equals(target.Destination, StringComparison.OrdinalIgnoreCase));
            if(previous!=null) target.Recommended=previous.Target.Recommended;
            var card = new InstallCard(target, manual);
            card.PropertyChanged += delegate(object sender, PropertyChangedEventArgs e) {
                if (e.PropertyName == "Selected" && !batch) {
                    if(category=="已选" && !busy) ShowCards(); else UpdateSelection();
                }
            };
            if (previous == null) items.Add(card);
            else items[items.IndexOf(previous)] = card;
            return card;
        }

        private async Task InstallAsync()
        {
            var queue = items.Where(item => item.Selected).ToArray();
            if (queue.Length == 0) return;
            if(queue.Any(i=>!cards.Items.Contains(i))) {
                category="已选"; search.Clear(); ShowCards();
                SetStatus("已列出全部勾选项，请核对后再点击安装。",Blue);
                return;
            }
            installing=true;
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
                    progress.IsIndeterminate=true;
                    SetStatus(String.Format("正在安装 {0}/{1} · {2}", i + 1, queue.Length, item.Target.App), Blue);
                    try
                    {
                        string result = await Task.Run(() => {
                            if(!Probe(item.Source).Any(t=>String.Equals(t.Key,item.Target.Key,StringComparison.OrdinalIgnoreCase)))
                                throw new IOException("软件路径或配置已变更，请重新扫描。");
                            return Install(item.Target);
                        });
                        item.Target.Current=true;
                        item.Target.Busy=false;
                        item.Target.Error=null;
                        item.Selected=item.Target.NeedsEnable;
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
                    progress.IsIndeterminate=false;
                    progress.Value = i + 1;
                }
                int failed = queue.Length - succeeded;
                SetStatus(failed == 0 ? "安装完成 · 成功 " + succeeded + " 项" :
                    String.Format("处理结束 · 成功 {0} 项，待处理 {1} 项", succeeded, failed), failed == 0 ? Green : Red);
                if(queue.Any(i=>i.Target.NeedsEnable && i.Target.Current))
                    SetStatus(status.Text+" · Blender 需手动启用",Brushes.DarkOrange);
                AppendLog(status.Text);
                if(category=="已选") {
                    category="全部"; ShowCards();
                    cards.ItemsSource=queue.Concat(items.Except(queue)).ToArray();
                }
            }
            finally { installing=false; progress.Visibility=Visibility.Collapsed; SetBusy(false); }
        }

        private bool InGroup(InstallCard i,string group) {
            return group=="全部" || group==i.Target.App || (group=="常用" && (i.Target.Recommended || i.Manual)) || (group=="已选" && i.Selected);
        }

        private void ShowCards()
        {
            string query=search.Text.Trim();
            var visible = items.Where(i=>query.Length==0 ? InGroup(i,category) :
                (i.Title+" "+i.Target.Exe+" "+i.Destination).IndexOf(query,StringComparison.OrdinalIgnoreCase)>=0).ToArray();
            cards.ItemsSource = visible;
            cardScroll.ScrollToTop();
            empty.Visibility = visible.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
            empty.Text = visible.Length == 0 ? (items.Count == 0
                ? "软件环境会显示在这里，也可以手动添加软件目录。"
                : query.Length>0 ? "没有匹配结果。粘贴软件完整路径后按回车添加。" : category=="已选" ? "还没有勾选软件。" : "这个分类暂无可安装的软件。") : "";
            foreach (var filter in filters)
            {
                int count = items.Count(i=>InGroup(i,filter.Key));
                filter.Value.Foreground=query.Length==0 && filter.Key==category ? Blue : Muted;
                filter.Value.Content = filter.Key + " " + count;
                filter.Value.Background = query.Length==0 && filter.Key == category ? Brushes.White : Brushes.Transparent;
                filter.Value.BorderBrush = query.Length==0 && filter.Key == category ? (Brush)window.Resources["Line"] : Brushes.Transparent;
            }
            UpdateSelection();
        }

        private void SetBusy(bool value)
        {
            busy = value;
            search.IsEnabled=Control<Button>("None").IsEnabled=Control<Button>("Clear").IsEnabled=!busy;
            scan.IsEnabled = add.IsEnabled = cards.IsEnabled = Control<Panel>("Filters").IsEnabled = !busy;
            UpdateSelection();
        }

        private void UpdateSelection()
        {
            int count = items.Count(item => item.Selected);
            filters["已选"].Content="已选 "+count;
            int hidden=count-cards.Items.OfType<InstallCard>().Count(i=>i.Selected);
            selection.Text = hidden>0 ? "已选 "+count+" 项，含隐藏 "+hidden+" 项" : "已选 "+count+" 项";
            install.Content = hidden>0 ? "核对已选 ("+count+")" : count==0 ? "请先选择软件" :
                items.Any(i=>i.Selected && i.State=="待处理") ? "重试所选 ("+count+")" :
                items.Where(i=>i.Selected).All(i=>i.Target.Current) ? "重新校验 / 启用" : "安装 / 更新 ("+count+")";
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


