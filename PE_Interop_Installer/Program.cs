using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;
using System.Text;
using System.Text.RegularExpressions;
using System.Xml;
using Microsoft.Win32;

[assembly: System.Runtime.Versioning.TargetFramework(".NETFramework,Version=v4.8")]

internal static partial class Program
{
    [STAThread]
    private static void Main(string[] args)
    {
        if (args.Length == 2 && args[0] == "--scan")
        {
            File.WriteAllLines(args[1], FindTargets().Select(t => t.ToString()), Encoding.UTF8);
            return;
        }
        new System.Windows.Application().Run(CreateWindow());
    }

    private sealed class Target
    {
        public string App, Exe, Destination, Version, LanguageRoot;
        public bool Recommended;
        public override string ToString()
        {
            return App + " " + Version + (Recommended ? " · 推荐" : "") + "    " + Destination;
        }
    }

    private static readonly string Local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
    private static readonly string Roaming = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
    private static readonly string[] ExeNames = { "PostEngineer.exe", "3dsmax.exe", "blender.exe" };

    private static string[] Directories(string path)
    {
        if (String.IsNullOrWhiteSpace(path)) return new string[0];
        try { return Directory.GetDirectories(path); }
        catch (IOException) { return new string[0]; }
        catch (UnauthorizedAccessException) { return new string[0]; }
    }

    private static string[] Running(string name)
    {
        var paths = new List<string>();
        foreach (var process in Process.GetProcessesByName(Path.GetFileNameWithoutExtension(name)))
        {
            using (process)
            {
                try { paths.Add(process.MainModule.FileName); }
                catch (System.ComponentModel.Win32Exception) { paths.Add(""); }
                catch (InvalidOperationException) { }
            }
        }
        return paths.ToArray();
    }

    private static IEnumerable<string> KnownRoots()
    {
        var keys = new[] { Registry.CurrentUser, Registry.LocalMachine };
        foreach (var hive in keys)
        {
            foreach (string name in ExeNames)
            {
                using (var key = hive.OpenSubKey(@"Software\Microsoft\Windows\CurrentVersion\App Paths\" + name))
                {
                    var value = key == null ? null : key.GetValue(null) as string;
                    if (!String.IsNullOrWhiteSpace(value))
                        yield return Path.GetDirectoryName(value.Trim('"'));
                }
                foreach (string exe in Running(name))
                    if (File.Exists(exe)) yield return Path.GetDirectoryName(exe);
            }
            foreach (string path in new[] {
                @"Software\Microsoft\Windows\CurrentVersion\Uninstall",
                @"Software\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall" })
            using (var key = hive.OpenSubKey(path))
            {
                if (key == null) continue;
                foreach (string entry in key.GetSubKeyNames())
                using (var product = key.OpenSubKey(entry))
                {
                    if (product == null) continue;
                    string title = product.GetValue("DisplayName", "") as string ?? "";
                    if (Regex.IsMatch(title, "PostEngineer|3ds Max|Blender", RegexOptions.IgnoreCase))
                        yield return product.GetValue("InstallLocation", "") as string;
                }
            }
        }
    }

    private static List<Target> FindTargets()
    {
        var roots = new HashSet<string>(KnownRoots().Where(s => !String.IsNullOrWhiteSpace(s)), StringComparer.OrdinalIgnoreCase);
        var scanRoots = new List<string> {
            Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles),
            Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
            Path.Combine(Local, "Programs"),
            Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory)
        };
        foreach (var drive in DriveInfo.GetDrives())
        {
            if (drive.DriveType != DriveType.Fixed) continue;
            scanRoots.AddRange(Directories(drive.RootDirectory.FullName).Where(IsSearchFolder));
            roots.Add(drive.RootDirectory.FullName);
        }
        foreach (string root in scanRoots.Distinct(StringComparer.OrdinalIgnoreCase))
            Scan(root, 3, roots);
        var targets = roots.SelectMany(GetTargets).GroupBy(t => t.App + "|" + t.Destination, StringComparer.OrdinalIgnoreCase)
            .Select(g => g.OrderByDescending(t => t.Recommended).First()).ToList();
        foreach (var group in targets.GroupBy(t => t.App))
        {
            var best = group.OrderByDescending(t => Running(Path.GetFileName(t.Exe)).Contains(t.Exe, StringComparer.OrdinalIgnoreCase))
                .ThenByDescending(t => t.Recommended).ThenByDescending(t => t.Version, StringComparer.OrdinalIgnoreCase).First();
            foreach (Target target in group) target.Recommended = target == best;
        }
        return targets.OrderByDescending(t => t.Recommended)
            .ThenBy(t => Array.IndexOf(new[] { "PE", "3ds Max", "Blender" }, t.App))
            .ThenByDescending(t => t.Version).ToList();
    }

    private static bool IsSearchFolder(string path)
    {
        return Regex.IsMatch(Path.GetFileName(path), "postengineer|^pe[-_ ]|blender|3ds|max|autodesk|program|tools|software|app|ruanjian|软件|平台",
                             RegexOptions.IgnoreCase);
    }

    private static void Scan(string root, int depth, HashSet<string> roots)
    {
        if (String.IsNullOrWhiteSpace(root)) return;
        roots.Add(root);
        if (depth == 0) return;
        foreach (string child in Directories(root))
        {
            if (depth == 3 && !IsSearchFolder(child)) continue;
            try
            {
                if ((File.GetAttributes(child) & FileAttributes.ReparsePoint) == 0)
                    Scan(child, depth - 1, roots);
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
    }

    private static IEnumerable<Target> GetTargets(string root)
    {
        if (!Path.IsPathRooted(root)) yield break;
        string exe = Path.Combine(root, "PostEngineer.exe");
        string plugins = Path.Combine(root, "Plugins");
        if (File.Exists(exe) && File.Exists(Path.Combine(root, "3dgs.dll")) && Directory.Exists(plugins) && IsX64(exe))
            yield return new Target { App="PE", Exe=exe, Destination=plugins, Version=Path.GetFileName(root),
                                      Recommended=File.Exists(Path.Combine(plugins,"PENativeBridge.plu")) };
        exe = Path.Combine(root, "3dsmax.exe");
        if (File.Exists(exe))
        {
            int major = FileVersionInfo.GetVersionInfo(exe).FileMajorPart;
            if (major == 25 || major == 28)
            foreach (string profile in Directories(Path.Combine(Local, @"Autodesk\3dsMax\" + (major + 1998) + " - 64bit")))
            {
                if (!Regex.IsMatch(Path.GetFileName(profile), "^[A-Za-z]{3}$")) continue;
                string ui = Directories(profile).Select(p => Path.Combine(p, "UI"))
                    .FirstOrDefault(p => File.Exists(Path.Combine(p, "MaxManaged.xaml")));
                if (ui != null)
                    yield return new Target { App="3ds Max", Exe=exe, Version=(major+1998).ToString(),
                        Destination=profile, LanguageRoot=ui,
                        Recommended=File.Exists(Path.Combine(profile, @"scripts\PE_Max_Bridge\pe_max_bridge.py")) };
            }
        }
        exe = Path.Combine(root, "blender.exe");
        if (File.Exists(exe))
        {
            var version = FileVersionInfo.GetVersionInfo(exe);
            if ((version.FileMajorPart == 3 && version.FileMinorPart >= 3) || version.FileMajorPart == 4 || version.FileMajorPart == 5)
            {
                string label = version.FileMajorPart + "." + version.FileMinorPart;
                string profile = Path.Combine(Roaming, @"Blender Foundation\Blender", label);
                string addons = Path.Combine(profile, @"scripts\addons");
                yield return new Target { App="Blender", Exe=exe, Version=label, Destination=addons,
                    Recommended=Directory.Exists(Path.Combine(addons,"pe_blender_bridge")) };
            }
        }
    }

    private static bool IsX64(string exe)
    {
        try
        {
            using (var reader = new BinaryReader(File.OpenRead(exe)))
            {
                reader.BaseStream.Position = 60;
                reader.BaseStream.Position = reader.ReadInt32();
                return reader.ReadUInt32() == 0x4550 && reader.ReadUInt16() == 0x8664;
            }
        }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
    }

    private static byte[] Read(ZipArchive archive, string name)
    {
        var entry=archive.GetEntry(name);
        if(entry==null) throw new IOException("安装包缺少 "+name);
        using(var buffer=new MemoryStream())
        using(var source=entry.Open()){ source.CopyTo(buffer); return buffer.ToArray(); }
    }

    private static string Install(Target target)
    {
        if (Running(Path.GetFileName(target.Exe)).Any(path => target.App=="Blender" ||
                path.Length==0 || path.Equals(target.Exe,StringComparison.OrdinalIgnoreCase)))
            throw new InvalidOperationException("软件正在运行，请退出后重试。");
        var files=new Dictionary<string,byte[]>(StringComparer.OrdinalIgnoreCase);
        using(var stream=Assembly.GetExecutingAssembly().GetManifestResourceStream("PEInterop.payload.zip"))
        using(var archive=new ZipArchive(stream,ZipArchiveMode.Read))
        {
            Action<string,string> add=(entry,path)=>files.Add(SafePath(target.Destination,path),Read(archive,entry));
            if(target.App=="PE") add("PE/PENativeBridge.plu","PENativeBridge.plu");
            else if(target.App=="Blender")
            {
                foreach(var entry in archive.Entries.Where(e=>e.FullName.StartsWith("Blender/") && e.Name.Length>0))
                    add(entry.FullName,entry.FullName.Substring("Blender/".Length));
            }
            else
            {
                foreach(string name in new[]{"PE_Max_Bridge.ms","launch_bridge.py","pe_max_bridge.py","penb.py",
                    target.Version=="2023" ? "PEMaxMeshWriter_25.dll" : "PEMaxMeshWriter_28.dll"})
                    add("Max/"+name,@"scripts\PE_Max_Bridge\"+name);
                add("Max/PE_Max_Bridge_startup.ms",@"scripts\startup\PE_Max_Bridge_startup.ms");
                add("Max/PE_Max_Bridge.mcr",@"usermacros\PE_Max_Bridge.mcr");
                string tab=Encoding.UTF8.GetString(Read(archive,"Max/PE_Max_Bridge.ribbon.xaml")).Trim().TrimStart('\uFEFF');
                string workspaces=Path.Combine(target.LanguageRoot,@"Workspaces\usersave");
                var configs=new List<string>{Path.Combine(target.LanguageRoot,"MaxManaged.xaml")};
                if(Directory.Exists(workspaces)) configs.AddRange(Directory.GetFiles(workspaces,"*.ribbonconfig.xaml"));
                foreach(string config in configs) files.Add(config,Encoding.UTF8.GetBytes(UpdateRibbon(File.ReadAllText(config),tab)));
            }
        }
        string backup=Path.Combine(Local,"PEInteropBackups",DateTime.Now.ToString("yyyyMMdd-HHmmss")+"-"+Guid.NewGuid().ToString("N").Substring(0,6));
        var changed=new List<KeyValuePair<string,string>>();
        try
        {
            foreach(var file in files)
            {
                string previous=null;
                if(File.Exists(file.Key))
                {
                    if(File.ReadAllBytes(file.Key).SequenceEqual(file.Value)) continue;
                    previous=SafePath(backup,file.Key.Substring(target.Destination.TrimEnd('\\').Length).TrimStart('\\'));
                    Directory.CreateDirectory(Path.GetDirectoryName(previous));
                    File.Copy(file.Key,previous);
                }
                WriteAtomically(file.Key,file.Value);
                changed.Add(new KeyValuePair<string,string>(file.Key,previous));
            }
        }
        catch(Exception error)
        {
            var rollbackErrors=new List<string>();
            foreach(var file in changed.AsEnumerable().Reverse())
            {
                try
                {
                    if(file.Value==null) File.Delete(file.Key);
                    else WriteAtomically(file.Key,File.ReadAllBytes(file.Value));
                }
                catch(IOException rollback) { rollbackErrors.Add(rollback.Message); }
                catch(UnauthorizedAccessException rollback) { rollbackErrors.Add(rollback.Message); }
            }
            if(rollbackErrors.Count>0) throw new IOException(error.Message+"。恢复时遇到错误，备份位于 "+backup,error);
            throw;
        }
        string result=target.App+" "+target.Version+(changed.Count==0 ? " · 已是当前版本" : " · 已安装 "+changed.Count+" 个文件");
        if(target.App=="Blender") result+=EnableBlender(target,backup);
        if(Directory.Exists(backup)) result=result.TrimEnd('。')+"。备份 "+backup;
        return result;
    }

    private static string EnableBlender(Target target,string backup)
    {
        string script=Path.Combine(Path.GetTempPath(),"pe-enable-"+Guid.NewGuid().ToString("N")+".py");
        try
        {
            string profile=Directory.GetParent(Directory.GetParent(target.Destination).FullName).FullName;
            string preferences=Path.Combine(profile,@"config\userpref.blend");
            if(File.Exists(preferences))
            {
                Directory.CreateDirectory(backup);
                File.Copy(preferences,Path.Combine(backup,"userpref.blend"),true);
            }
            File.WriteAllText(script,
                "import bpy\n" +
                "if 'pe_blender_bridge' not in bpy.context.preferences.addons:\n" +
                "    assert bpy.ops.preferences.addon_enable(module='pe_blender_bridge') == {'FINISHED'}\n" +
                "    assert bpy.ops.wm.save_userpref() == {'FINISHED'}\n",Encoding.UTF8);
            var info=new ProcessStartInfo(target.Exe,
                "--background --disable-autoexec --python-exit-code 11 --python \""+script+"\"") {
                UseShellExecute=false, CreateNoWindow=true, WorkingDirectory=Path.GetDirectoryName(target.Exe)
            };
            using(var process=Process.Start(info))
            {
                if(!process.WaitForExit(30000))
                {
                    process.Kill();
                    return "。自动启用超时，可在 Blender 插件偏好设置里启用 PostEngineer Bridge。";
                }
                if(process.ExitCode!=0) return "。自动启用失败，可在 Blender 插件偏好设置里启用 PostEngineer Bridge。";
            }
            return "。插件已启用。";
        }
        catch(IOException) { return "。请在 Blender 插件偏好设置里启用 PostEngineer Bridge。"; }
        catch(System.ComponentModel.Win32Exception) { return "。请在 Blender 插件偏好设置里启用 PostEngineer Bridge。"; }
        finally { if(File.Exists(script)) File.Delete(script); }
    }

    private static string SafePath(string root,string relative)
    {
        string prefix=Path.GetFullPath(root).TrimEnd('\\')+"\\";
        string path=Path.GetFullPath(Path.Combine(prefix,relative));
        if(!path.StartsWith(prefix,StringComparison.OrdinalIgnoreCase)) throw new IOException("文件超出安装目录。");
        return path;
    }

    private static void WriteAtomically(string path,byte[] data)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path));
        string temporary=path+"."+Guid.NewGuid().ToString("N")+".tmp";
        try
        {
            File.WriteAllBytes(temporary,data);
            if(File.Exists(path)) File.Replace(temporary,path,null);
            else File.Move(temporary,path);
        }
        finally { if(File.Exists(temporary)) File.Delete(temporary); }
    }

    private static string UpdateRibbon(string source,string tab)
    {
        var existing=new Regex(@"<wpfcust:MaxRibbonTab\b[^>]*\bName=""PEMaxBridgeTab""[^>]*>.*?</wpfcust:MaxRibbonTab>",RegexOptions.Singleline);
        var resources=new Regex(@"(?m)^[ \t]*<MaxRibbonControl.Resources>");
        string result;
        if(existing.IsMatch(source))
        {
            bool first=true;
            result=existing.Replace(source,delegate(Match match) {
                if(!first) return "";
                first=false; return tab;
            });
        }
        else result=resources.Replace(source,match=>"  "+tab+"\r\n"+match.Value,1);
        var xml=new XmlDocument();
        xml.XmlResolver=null;
        xml.LoadXml(result);
        if(xml.DocumentElement.LocalName!="MaxRibbonControl" || existing.Matches(result).Count!=1)
            throw new IOException("无法更新 Max 的石墨区配置。");
        return result;
    }
}
