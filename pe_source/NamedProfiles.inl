// Named batch configurations. Included after the existing PEVC command helpers.
struct NamedProfile { std::string name, root, manifest; };
static HWND g_profileWindow = NULL;
static std::string g_profileWindowProject;

static std::string profileFile()
{
    const std::string directory = getProjectCacheDirectory();
    if (directory.empty()) return std::string();
    return joinPath(directory, "named_animations.ini");
}
static bool validProfileName(const std::string& name)
{
    return !name.empty() && name.size() <= 120 && name.find_first_of("[]|\r\n=\t") == std::string::npos &&
        name.front() != ' ' && name.back() != ' ';
}
static bool readProfile(const char* name, NamedProfile& profile)
{
    if (!name || !validProfileName(name) || profileFile().empty()) return false;
    char root[4096] = {}, manifest[4096] = {};
    GetPrivateProfileStringA(name,"root","",root,sizeof(root),profileFile().c_str());
    GetPrivateProfileStringA(name,"manifest","",manifest,sizeof(manifest),profileFile().c_str());
    profile = {name,root,manifest};
    return !profile.root.empty() && !profile.manifest.empty();
}
static std::string profileManifest(const NamedProfile& profile)
{
    // Resolve saved relative paths only against this project, never a global fallback.
    return isAbsolutePath(profile.manifest) ? profile.manifest : joinPath(getProjectDirectory(),profile.manifest);
}
static bool saveProfile(NamedProfile profile)
{
    if (!validProfileName(profile.name) || profile.root.empty() || profile.root[0] != '/' ||
        profile.root.find_first_of("\r\n|") != std::string::npos || profileFile().empty()) return false;
    profile.root = normalizeFieldPath(profile.root.c_str());
    const std::string full = profileManifest(profile);
    const DWORD attrs = GetFileAttributesA(full.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
    const std::string prefix = getProjectDirectory() + "\\";
    if (_strnicmp(full.c_str(),prefix.c_str(),prefix.size()) == 0) profile.manifest = full.substr(prefix.size());
    else profile.manifest = full;
    if (profile.manifest.find_first_of("\r\n|") != std::string::npos) return false;
    if (!ensureDirectory(getProjectCacheDirectory())) return false;
    const std::string file = profileFile(), temp = file + ".tmp";
    if (GetFileAttributesA(file.c_str()) == INVALID_FILE_ATTRIBUTES) DeleteFileA(temp.c_str());
    if (GetFileAttributesA(file.c_str()) != INVALID_FILE_ATTRIBUTES && !CopyFileA(file.c_str(),temp.c_str(),FALSE)) return false;
    if (!WritePrivateProfileStringA(profile.name.c_str(),"root",profile.root.c_str(),temp.c_str()) ||
        !WritePrivateProfileStringA(profile.name.c_str(),"manifest",profile.manifest.c_str(),temp.c_str())) return false;
    WritePrivateProfileStringA(NULL,NULL,NULL,temp.c_str());
    return MoveFileExA(temp.c_str(),file.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH) != FALSE;
}
static bool profileActive(const NamedProfile& p)
{
    return !g_batchBindings.empty() && !g_batchPendingBind &&
        _stricmp(g_activeBatchRootPath.c_str(), normalizeFieldPath(p.root.c_str()).c_str()) == 0 &&
        _stricmp(g_activeBatchManifestPath.c_str(), profileManifest(p).c_str()) == 0;
}
static FX_PTR PEVC_SaveProfile(FX_STR text)
{
    if (!text) return 0;
    std::string value(text);
    size_t a=value.find('|'), b=a==std::string::npos ? a : value.find('|',a+1);
    if (a==std::string::npos || b==std::string::npos) return 0;
    return saveProfile({value.substr(0,a),value.substr(a+1,b-a-1),value.substr(b+1)}) ? 1 : 0;
}
static bool prepareProfile(const NamedProfile& profile, std::string& error)
{
    std::vector<BatchDirectBinding> items;
    int fps=12;
    const std::string manifest=profileManifest(profile);
    if (!loadBatchManifest(manifest,items,fps,error)) return false;
    for (auto& item: items) {
        VertexCache cache;
        if (!loadCacheFile(item.cachePath,cache,error)) {
            error=profile.name+" / "+item.objectName+": "+error;
            return false;
        }
    }
    return true;
}
static FX_PTR PEVC_PrepareProfile(FX_STR name)
{
    NamedProfile profile; std::string error;
    if (!readProfile(name,profile) || !prepareProfile(profile,error)) {
        logLine(("PEVC prepare profile failed: "+error).c_str()); return 0;
    }
    logLine(("PEVC profile prepared: "+profile.name).c_str()); return 1;
}
static FX_PTR PEVC_PrepareAllProfiles(FX_PTR)
{
    std::vector<char> names(65536,0);
    GetPrivateProfileSectionNamesA(names.data(),static_cast<DWORD>(names.size()),profileFile().c_str());
    int prepared=0;
    for (const char* name=names.data(); *name; name+=strlen(name)+1) {
        NamedProfile profile; std::string error;
        if (!readProfile(name,profile) || !prepareProfile(profile,error)) {
            logLine(("PEVC prepare profile failed: "+std::string(name)+" "+error).c_str());
            continue;
        }
        ++prepared;
    }
    char message[128]; std::snprintf(message,sizeof(message),"PEVC prepared profiles: %d",prepared);
    logLine(message); return prepared;
}
static FX_PTR PEVC_BindProfile(FX_STR name)
{
    NamedProfile p;
    g_namedPlayAfterBind = false;
    if (!readProfile(name,p) || GetFileAttributesA(profileManifest(p).c_str()) == INVALID_FILE_ATTRIBUTES) {
        logLine("PEVC named profile or manifest not found in current project."); return 0;
    }
    FX_PTR result = PEVC_BindBatchAtRoot(p.root.c_str(),profileManifest(p).c_str());
    if (!g_batchPendingBind && result) PEVC_PauseBatch(0);
    return result;
}
static FX_PTR PEVC_PlayProfile(FX_STR name)
{
    NamedProfile p;
    if (!readProfile(name,p)) return 0;
    if (profileActive(p)) return PEVC_PlayBatch(0);
    FX_PTR result = PEVC_BindProfile(name);
    if (!result) return 0;
    if (g_batchPendingBind) { g_namedPlayAfterBind = true; return 1; }
    return PEVC_PlayBatch(0);
}
static bool profilePending(const NamedProfile& p)
{
    return g_batchPendingBind && _stricmp(g_batchPendingRootPath.c_str(),normalizeFieldPath(p.root.c_str()).c_str())==0 &&
        _stricmp(g_batchPendingManifestPath.c_str(),profileManifest(p).c_str())==0;
}
static FX_PTR namedControl(FX_STR name, int action)
{
    NamedProfile p;
    if (!readProfile(name,p)) return 0;
    if (profilePending(p)) { g_namedPlayAfterBind=false; PEVC_StopBatch(0); return 1; }
    if (!profileActive(p)) return 0;
    if (action==0) return PEVC_PauseBatch(0);
    if (action==1) return PEVC_StopBatchPlayback(0);
    PEVC_UnloadBatch(0); return 1;
}
static FX_PTR PEVC_PauseProfile(FX_STR name) { return namedControl(name,0); }
static FX_PTR PEVC_StopProfile(FX_STR name) { return namedControl(name,1); }
static FX_PTR PEVC_UnloadProfile(FX_STR name) { return namedControl(name,2); }

static std::string profileText(HWND window,int id)
{
    char text[4096]={}; GetDlgItemTextA(window,id,text,sizeof(text)); return text;
}
static void refreshProfiles(HWND window)
{
    HWND combo=GetDlgItem(window,101);
    SendMessageA(combo,CB_RESETCONTENT,0,0);
    std::vector<char> names(65536,0);
    GetPrivateProfileSectionNamesA(names.data(),static_cast<DWORD>(names.size()),profileFile().c_str());
    for (const char* p=names.data();*p;p+=strlen(p)+1) SendMessageA(combo,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(p));
}
static void profileLabel(HWND window,const wchar_t* text) { SetDlgItemTextW(window,120,text); }
static LRESULT CALLBACK profileWindowProc(HWND window,UINT message,WPARAM wp,LPARAM lp)
{
    if (message==WM_CLOSE) { DestroyWindow(window); return 0; }
    if (message==WM_DESTROY) { g_profileWindow=NULL; return 0; }
    if (message!=WM_COMMAND) return DefWindowProcW(window,message,wp,lp);
    const std::string currentProject = getProjectDirectory();
    if (!currentProject.empty() && !g_profileWindowProject.empty() && g_profileWindowProject != currentProject) {
        g_profileWindowProject = currentProject;
        refreshProfiles(window);
        profileLabel(window,L"\u9879\u76ee\u5df2\u5207\u6362\uff0c\u52a8\u753b\u914d\u7f6e\u5df2\u5237\u65b0\u3002");
    }
    const int id=LOWORD(wp);
    if (id==101 && HIWORD(wp)==CBN_SELCHANGE) {
        int index=static_cast<int>(SendDlgItemMessageA(window,101,CB_GETCURSEL,0,0));
        if (index < 0 || SendDlgItemMessageA(window,101,CB_GETLBTEXTLEN,index,0) >= 512) return 0;
        char name[512]={}; SendDlgItemMessageA(window,101,CB_GETLBTEXT,index,reinterpret_cast<LPARAM>(name));
        NamedProfile p;
        if (readProfile(name,p)) { SetDlgItemTextA(window,102,p.root.c_str()); SetDlgItemTextA(window,103,p.manifest.c_str()); }
        return 0;
    }
    if (id==104) {
        std::string path;
        if (getSelectedFieldPath(path)) SetDlgItemTextA(window,102,path.c_str());
        else profileLabel(window,L"\u8bf7\u5148\u5728 PE \u4e2d\u9009\u62e9\u52a8\u753b\u6a21\u578b\u7684\u7236\u8282\u70b9\u3002");
    } else if (id==105) {
        char path[MAX_PATH*4]={};
        if (selectBatchManifest(path,sizeof(path))) SetDlgItemTextA(window,103,path);
    } else if (id==106) {
        NamedProfile p={profileText(window,101),profileText(window,102),profileText(window,103)}, existing;
        if (readProfile(p.name.c_str(),existing) && MessageBoxW(window,L"\u8986\u76d6\u8fd9\u4e2a\u540d\u79f0\u7684\u7ed1\u5b9a\u914d\u7f6e\uff1f",L"PEVC",MB_YESNO|MB_ICONQUESTION)!=IDYES) return 0;
        if (saveProfile(p)) { refreshProfiles(window); SetDlgItemTextA(window,101,p.name.c_str()); profileLabel(window,L"\u5df2\u4fdd\u5b58\u3002\u4ee5\u540e\u9009\u62e9\u540d\u79f0\u5373\u53ef\u64ad\u653e\uff1b\u65e0\u9700\u518d\u6b21\u586b\u5199\u8def\u5f84\u3002"); }
        else profileLabel(window,L"\u4fdd\u5b58\u5931\u8d25\uff1a\u68c0\u67e5\u540d\u79f0\u3001\u7236\u8282\u70b9\u3001\u6e05\u5355\u6587\u4ef6\u53ca\u9879\u76ee\u5199\u5165\u6743\u9650\u3002");
    } else if (id>=110 && id<=114) {
        std::string name=profileText(window,101);
        FX_PTR result=0;
        if(id==110) result=PEVC_BindProfile(name.c_str());
        if(id==111) result=PEVC_PlayProfile(name.c_str());
        if(id==112) result=PEVC_PauseProfile(name.c_str());
        if(id==113) result=PEVC_StopProfile(name.c_str());
        if(id==114) result=PEVC_UnloadProfile(name.c_str());
        profileLabel(window,result ? (g_batchPendingBind ? L"\u6b63\u5728\u7b49\u5f85\u76ee\u6807\u573a\u666f\u5c31\u7eea\uff0c\u6700\u591a\u91cd\u8bd5 20 \u6b21\uff1b\u53ef\u6309\u505c\u6b62\u53d6\u6d88\u3002" : L"\u64cd\u4f5c\u5b8c\u6210\u3002") : L"\u64cd\u4f5c\u672a\u5b8c\u6210\uff1a\u8bf7\u5148\u4fdd\u5b58\u914d\u7f6e\uff0c\u6216\u68c0\u67e5\u7ed1\u5b9a\u548c\u65e5\u5fd7\u3002");
    }
    return 0;
}
static FX_PTR PEVC_ShowProfiles(FX_PTR)
{
    if (getProjectDirectory().empty()) { MessageBoxW(NULL,L"\u8bf7\u5148\u6253\u5f00\u5e76\u4fdd\u5b58 PE \u9879\u76ee\u3002",L"PEVC",MB_OK); return 0; }
    const std::string currentProject = getProjectDirectory();
    if (g_profileWindow) {
        if (!currentProject.empty() && g_profileWindowProject != currentProject) {
            g_profileWindowProject = currentProject;
            refreshProfiles(g_profileWindow);
        }
        ShowWindow(g_profileWindow,SW_SHOW);
        SetWindowPos(g_profileWindow,HWND_TOP,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_SHOWWINDOW);
        SetForegroundWindow(g_profileWindow); return 1;
    }
    HINSTANCE instance=NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCSTR>(&PEVC_ShowProfiles),&instance);
    WNDCLASSW cls={}; cls.lpfnWndProc=profileWindowProc; cls.hInstance=instance; cls.lpszClassName=L"PEVCNamedProfiles24";
    cls.hCursor=LoadCursor(NULL,IDC_ARROW); cls.hbrBackground=reinterpret_cast<HBRUSH>(COLOR_BTNFACE+1);
    RegisterClassW(&cls);
    g_profileWindowProject=getProjectDirectory();
    HWND w=CreateWindowExW(WS_EX_TOOLWINDOW,cls.lpszClassName,L"PEVC \u52a8\u753b\u914d\u7f6e",WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU, CW_USEDEFAULT,CW_USEDEFAULT,620,330,FxGetMainAppHwnd(),NULL,instance,NULL);
    if(!w) return 0; g_profileWindow=w;
    auto control=[&](const wchar_t* type,const wchar_t* text,int id,int x,int y,int width,int height,DWORD extra) {
        HWND c=CreateWindowExW(0,type,text,WS_CHILD|WS_VISIBLE|extra,x,y,width,height,w,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),instance,NULL);
        SendMessage(c,WM_SETFONT,reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)),TRUE);
    };
    control(L"STATIC",L"\u52a8\u753b\u540d\u79f0",0,15,18,80,22,0);
    control(L"COMBOBOX",L"",101,95,14,490,180,CBS_DROPDOWN|WS_VSCROLL|WS_TABSTOP);
    control(L"STATIC",L"\u7236\u8282\u70b9",0,15,60,80,22,0);
    control(L"EDIT",L"/scene",102,95,56,370,24,WS_BORDER|ES_AUTOHSCROLL|WS_TABSTOP);
    control(L"BUTTON",L"\u4f7f\u7528\u9009\u4e2d",104,475,56,110,25,WS_TABSTOP);
    control(L"STATIC",L"\u6279\u91cf\u6e05\u5355",0,15,100,80,22,0);
    control(L"EDIT",L"",103,95,96,370,24,WS_BORDER|ES_AUTOHSCROLL|WS_TABSTOP);
    control(L"BUTTON",L"\u9009\u62e9\u6587\u4ef6",105,475,96,110,25,WS_TABSTOP);
    control(L"BUTTON",L"\u4fdd\u5b58\u914d\u7f6e",106,15,140,115,28,WS_TABSTOP);
    const wchar_t* labels[]={L"\u7ed1\u5b9a\uff08\u6682\u505c\uff09",L"\u64ad\u653e",L"\u6682\u505c",L"\u505c\u6b62",L"\u5378\u8f7d"};
    for(int i=0;i<5;++i) control(L"BUTTON",labels[i],110+i,15+i*115,185,110,30,WS_TABSTOP);
    control(L"STATIC",L"\u9996\u6b21\u586b\u5199\u5e76\u4fdd\u5b58\uff1b\u4e4b\u540e\u9009\u540d\u79f0\u5373\u53ef\u64ad\u653e\u3002\u4e00\u6b21\u63a7\u5236\u4e00\u4e2a\u6279\u91cf\u52a8\u753b\u3002",120,15,235,570,45,0);
    refreshProfiles(w); ShowWindow(w,SW_SHOW); SetWindowPos(w,HWND_TOP,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_SHOWWINDOW); return 1;
}
