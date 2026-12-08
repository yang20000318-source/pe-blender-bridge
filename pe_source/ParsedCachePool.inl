// Parsed files are retained separately from PE mesh keys and fitted transforms.
struct ParsedCacheEntry {
    std::string path;
    WIN32_FILE_ATTRIBUTE_DATA stamp;
    VertexCache cache;
    size_t bytes;
    ULONGLONG used;
};
static std::vector<ParsedCacheEntry> g_parsedCachePool;
static const size_t kParsedCacheBudget = size_t(512) * 1024 * 1024;

static bool sameCacheStamp(const WIN32_FILE_ATTRIBUTE_DATA& a, const WIN32_FILE_ATTRIBUTE_DATA& b)
{
    return a.nFileSizeHigh == b.nFileSizeHigh && a.nFileSizeLow == b.nFileSizeLow &&
        CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0;
}
static size_t cacheStorageBytes(const VertexCache& c)
{
    size_t bytes = sizeof(c) + c.faces.capacity()*sizeof(unsigned int) +
        (c.uvs.capacity()+c.colors.capacity()+c.materialColors.capacity())*sizeof(float) +
        c.faceMaterials.capacity()*sizeof(int) + c.frames.size()*sizeof(std::vector<float>);
    for (size_t i=0; i<c.frames.size(); ++i) bytes += c.frames[i].capacity()*sizeof(float);
    for (const auto& s : c.materialNames) bytes += sizeof(s)+s.capacity();
    for (const auto& s : c.materialTextures) bytes += sizeof(s)+s.capacity();
    return bytes;
}
static void retainParsedCache(const std::string& path, const WIN32_FILE_ATTRIBUTE_DATA& stamp,
    const VertexCache& cache, size_t bytes)
{
    if (bytes > kParsedCacheBudget) return;
    size_t retained = 0;
    for (const auto& entry : g_parsedCachePool) retained += entry.bytes;
    while (!g_parsedCachePool.empty() && retained > kParsedCacheBudget-bytes) {
        auto oldest = std::min_element(g_parsedCachePool.begin(), g_parsedCachePool.end(),
            [](const ParsedCacheEntry& a, const ParsedCacheEntry& b) { return a.used < b.used; });
        retained -= oldest->bytes;
        g_parsedCachePool.erase(oldest);
    }
    g_parsedCachePool.push_back({path, stamp, cache, bytes, GetTickCount64()});
}

template<class T> static bool binaryWrite(std::ofstream& out, const T& value)
{
    out.write(reinterpret_cast<const char*>(&value), sizeof(value)); return !!out;
}
template<class T> static bool binaryRead(std::ifstream& in, T& value)
{
    in.read(reinterpret_cast<char*>(&value), sizeof(value)); return !!in;
}
template<class T> static bool binaryWriteVector(std::ofstream& out, const std::vector<T>& values)
{
    const unsigned long long count = static_cast<unsigned long long>(values.size());
    if (!binaryWrite(out,count)) return false;
    if (count) out.write(reinterpret_cast<const char*>(values.data()), count*sizeof(T));
    return !!out;
}
template<class T> static bool binaryReadVector(std::ifstream& in, std::vector<T>& values,
    unsigned long long maximum)
{
    unsigned long long count=0; if (!binaryRead(in,count) || count>maximum) return false;
    const auto position=in.tellg();
    if (position<0) return false;
    in.seekg(0,std::ios::end); const auto end=in.tellg();
    in.seekg(position);
    if (end<position || count>static_cast<unsigned long long>(end-position)/sizeof(T)) return false;
    values.resize(static_cast<size_t>(count));
    if (count) in.read(reinterpret_cast<char*>(values.data()), count*sizeof(T));
    return !!in;
}
static bool binaryWriteString(std::ofstream& out, const std::string& value)
{
    const unsigned int length=static_cast<unsigned int>(value.size());
    if (!binaryWrite(out,length)) return false;
    if (length) out.write(value.data(),length);
    return !!out;
}
static bool binaryReadString(std::ifstream& in, std::string& value, unsigned int maximum=1024*1024)
{
    unsigned int length=0; if (!binaryRead(in,length) || length>maximum) return false;
    value.resize(length); if (length) in.read(&value[0],length); return !!in;
}
static std::string binaryCachePath(const std::string& source) { return source+".pevcbin"; }
static bool writeBinaryCache(const std::string& source, const WIN32_FILE_ATTRIBUTE_DATA& stamp,
    const VertexCache& cache)
{
    const std::string target=binaryCachePath(source), temporary=target+".tmp";
    std::ofstream out(temporary.c_str(),std::ios::binary|std::ios::trunc);
    if (!out) return false;
    const char magic[8]={'P','E','V','C','B','I','N','1'}; out.write(magic,sizeof(magic));
    const unsigned int format=1;
    bool ok=binaryWrite(out,format) && binaryWrite(out,stamp.nFileSizeHigh) &&
        binaryWrite(out,stamp.nFileSizeLow) && binaryWrite(out,stamp.ftLastWriteTime.dwHighDateTime) &&
        binaryWrite(out,stamp.ftLastWriteTime.dwLowDateTime) && binaryWrite(out,cache.version) &&
        binaryWrite(out,cache.pcount) && binaryWrite(out,cache.faceCount) && binaryWrite(out,cache.fps) &&
        binaryWrite(out,cache.bindFrame) && binaryWrite(out,cache.sourceStart) &&
        binaryWriteString(out,cache.space) && binaryWriteString(out,cache.topologyHash) &&
        binaryWriteVector(out,cache.faces) && binaryWriteVector(out,cache.uvs) &&
        binaryWriteVector(out,cache.faceMaterials) && binaryWriteVector(out,cache.colors) &&
        binaryWriteVector(out,cache.materialColors);
    unsigned long long count=static_cast<unsigned long long>(cache.frames.size());
    ok=ok && binaryWrite(out,count);
    for (size_t i=0; ok && i<cache.frames.size(); ++i) ok=binaryWriteVector(out,cache.frames[i]);
    count=static_cast<unsigned long long>(cache.materialNames.size()); ok=ok && binaryWrite(out,count);
    for (const auto& value: cache.materialNames) ok=ok && binaryWriteString(out,value);
    count=static_cast<unsigned long long>(cache.materialTextures.size()); ok=ok && binaryWrite(out,count);
    for (const auto& value: cache.materialTextures) ok=ok && binaryWriteString(out,value);
    out.flush(); ok=ok && !!out; out.close();
    if (!ok) { DeleteFileA(temporary.c_str()); return false; }
    if (!MoveFileExA(temporary.c_str(),target.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(temporary.c_str()); return false;
    }
    return true;
}
static bool readBinaryCache(const std::string& source, const WIN32_FILE_ATTRIBUTE_DATA& stamp,
    VertexCache& cache, bool standalone=false)
{
    const std::string file=standalone ? source : binaryCachePath(source);
    std::ifstream in(file.c_str(),std::ios::binary); if (!in) return false;
    char magic[8]={}; in.read(magic,sizeof(magic));
    const bool v1 = memcmp(magic,"PEVCBIN1",8)==0;
    const bool v2 = memcmp(magic,"PEVCBIN2",8)==0;
    unsigned int format=0,sizeHigh=0,sizeLow=0,timeHigh=0,timeLow=0;
    if (!in || (!v1 && !v2) || !binaryRead(in,format)) return false;
    if (v1) {
        if (format!=1 || !binaryRead(in,sizeHigh) || !binaryRead(in,sizeLow) ||
            !binaryRead(in,timeHigh) || !binaryRead(in,timeLow)) return false;
        if (!standalone && (sizeHigh!=stamp.nFileSizeHigh || sizeLow!=stamp.nFileSizeLow ||
            timeHigh!=stamp.ftLastWriteTime.dwHighDateTime || timeLow!=stamp.ftLastWriteTime.dwLowDateTime)) return false;
    } else if (format!=2 || !standalone) return false;
    VertexCache result;
    if (!binaryRead(in,result.version) || !binaryRead(in,result.pcount) ||
        !binaryRead(in,result.faceCount) || !binaryRead(in,result.fps) ||
        !binaryRead(in,result.bindFrame) || !binaryRead(in,result.sourceStart) ||
        result.version<1 || result.version>3 || result.fps<=0 || result.bindFrame<0 ||
        result.pcount<=0 || result.faceCount<=0 || result.pcount>100000000 || result.faceCount>100000000 ||
        !binaryReadString(in,result.space,64) || !binaryReadString(in,result.topologyHash) ||
        !binaryReadVector(in,result.faces,static_cast<unsigned long long>(result.faceCount)*3) ||
        result.faces.size()!=static_cast<size_t>(result.faceCount)*3 ||
        !binaryReadVector(in,result.uvs,static_cast<unsigned long long>(result.pcount)*8) ||
        !binaryReadVector(in,result.faceMaterials,static_cast<unsigned long long>(result.faceCount)) ||
        !binaryReadVector(in,result.colors,static_cast<unsigned long long>(result.pcount)*4) ||
        !binaryReadVector(in,result.materialColors,4000000)) return false;
    if (result.space!="local" && result.space!="world") return false;
    for (auto index: result.faces) if (index>=static_cast<unsigned int>(result.pcount)) return false;
    unsigned long long frameCount=0;
    if (!binaryRead(in,frameCount) || frameCount==0 || frameCount>1000000 || static_cast<unsigned long long>(result.bindFrame)>=frameCount) return false;
    result.frames.clear(); result.frames.reserve(static_cast<size_t>(frameCount));
    for (unsigned long long i=0;i<frameCount;++i) {
        std::vector<float> frame;
        if (!binaryReadVector(in,frame,static_cast<unsigned long long>(result.pcount)*3) ||
            frame.size()!=static_cast<size_t>(result.pcount)*3) return false;
        result.frames.push_back(std::move(frame));
    }
    unsigned long long count=0;
    if (!binaryRead(in,count) || count>100000) return false;
    result.materialNames.resize(static_cast<size_t>(count));
    for (auto& value: result.materialNames) if (!binaryReadString(in,value)) return false;
    if (!binaryRead(in,count) || count>100000) return false;
    result.materialTextures.resize(static_cast<size_t>(count));
    for (auto& value: result.materialTextures) if (!binaryReadString(in,value)) return false;
    if (in.peek()!=std::ifstream::traits_type::eof()) return false;
    cache=std::move(result); return true;
}

static bool loadCacheFile(const std::string& path, VertexCache& cache, std::string& error)
{
    const ULONGLONG started=GetTickCount64();
    char full[32768]; DWORD length=GetFullPathNameA(path.c_str(),sizeof(full),full,NULL);
    const std::string key=length && length<sizeof(full) ? full : path;
    WIN32_FILE_ATTRIBUTE_DATA before={};
    const bool stamped=GetFileAttributesExA(key.c_str(),GetFileExInfoStandard,&before)!=FALSE;
    for (size_t i=0;i<g_parsedCachePool.size();) {
        ParsedCacheEntry& entry=g_parsedCachePool[i];
        if (_stricmp(entry.path.c_str(),key.c_str())!=0) { ++i; continue; }
        if (stamped && sameCacheStamp(entry.stamp,before)) {
            cache=entry.cache; entry.used=GetTickCount64(); error.clear();
            char message[256];
            std::snprintf(message,sizeof(message),"PEVC parsed cache MEMORY: %llu ms frames=%llu vertices=%d",
                GetTickCount64()-started,static_cast<unsigned long long>(cache.frames.size()),cache.pcount);
            logLine(message); return true;
        }
        g_parsedCachePool.erase(g_parsedCachePool.begin()+i);
    }
    // Inspect contents before looking for a legacy sidecar: a stale sidecar must
    // never override a newly exported standalone binary file.
    std::ifstream probe(key.c_str(),std::ios::binary);
    char header[8]={}; probe.read(header,8); probe.close();
    const bool standalone=memcmp(header,"PEVCBIN",7)==0;
    if (standalone || stamped) {
        if (readBinaryCache(key,before,cache,standalone)) {
            const size_t bytes=cacheStorageBytes(cache);
            if (stamped) retainParsedCache(key,before,cache,bytes);
            error.clear();
            char message[256];
            std::snprintf(message,sizeof(message),"PEVC parsed cache BINARY%s: %llu ms samplesMB=%llu entries=%llu",
                standalone?" DIRECT":"",GetTickCount64()-started,
                static_cast<unsigned long long>(bytes/1024/1024),
                static_cast<unsigned long long>(g_parsedCachePool.size()));
            logLine(message); return true;
        }
        if (standalone) { error="invalid or truncated binary PEVC"; return false; }
    }
    if (!parseCacheFile(key,cache,error)) return false;
    WIN32_FILE_ATTRIBUTE_DATA after={}; const size_t bytes=cacheStorageBytes(cache);
    const bool unchanged=stamped && GetFileAttributesExA(key.c_str(),GetFileExInfoStandard,&after) &&
        sameCacheStamp(before,after);
    bool wroteBinary=false;
    if (unchanged) { retainParsedCache(key,after,cache,bytes); wroteBinary=writeBinaryCache(key,after,cache); }
    char message[256];
    std::snprintf(message,sizeof(message),"PEVC parsed cache TEXT: %llu ms samplesMB=%llu entries=%llu binary=%s",
        GetTickCount64()-started,static_cast<unsigned long long>(bytes/1024/1024),
        static_cast<unsigned long long>(g_parsedCachePool.size()),wroteBinary?"written":"skipped");
    logLine(message); return true;
}
