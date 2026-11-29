// SPDX-License-Identifier: GPL-3.0-or-later
#ifdef PSFOIL_PS5
#include <sys/socket.h>
// PS5 exports accept(), but the SDK's FreeBSD headers also advertise accept4().
// Use httplib's portable accept + FD_CLOEXEC fallback on this target.
#undef SOCK_CLOEXEC
#endif
#include "httplib.h"
#include "json.hpp"
#include "assets.h"
#include "platform.h"
#include "download.h"
#include "package.h"
#include "upload.h"
#include <dirent.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <limits.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <unistd.h>
using json=nlohmann::json;
static constexpr const char* VERSION=app_version;
static constexpr size_t CATALOG_LIMIT=48*1024*1024;
static std::mutex settings_lock, artwork_lock, tile_lock,metadata_refresh_lock,tile_work_lock;
// The titledb index is published as an immutable snapshot. Readers copy the
// shared_ptr under metadata_swap_lock (a pointer copy, never a scan) and then do
// their lookups with no lock held at all. Importing a 100 MB dump therefore
// cannot stall a catalogue request, and the previous index is released after the
// swap so its destruction happens off the request path too.
static std::mutex metadata_swap_lock;
static json settings;
static std::set<std::string> hosts;
static std::string data_dir, tile_status;
static std::map<std::string,std::map<std::string,std::string>> store_artwork;
static std::mutex sources_lock;
static std::map<std::string,std::map<std::string,json>> download_sources;
using MetadataIndex=json;
static std::shared_ptr<const MetadataIndex> metadata_index;
static std::atomic<bool> metadata_loaded{false};
static std::atomic<bool> metadata_loading{true};
static std::atomic<size_t> metadata_titles{0};
// Counts titles as they are parsed so the UI can show real progress instead of a
// static "loading" label during the 86 MiB dump.
static std::atomic<size_t> metadata_parse_count{0};
static std::atomic<bool> quit_requested{false};
static std::mutex library_lock;          // known_titles, library_files, local_files, library_published
// The installed-games walk is the only part of a catalogue request that touches
// the filesystem, so its result is published as an immutable snapshot: readers
// copy the pointer and return instead of waiting for a walk. A scan holds
// library_scan_lock (never library_lock) while it opens packages, so a slow or
// cold package cannot stall a request, and a request never queues behind a scan.
static std::mutex library_scan_lock;
static std::shared_ptr<const json> library_published;   // guarded by library_lock
static std::atomic<bool> library_stale{true};
static std::atomic<bool> library_scanning{false};
static std::atomic<bool> library_has_snapshot{false};
// True between a scan request and the worker picking it up, so a request can
// report "a walk is coming" instead of "nothing is happening".
static std::atomic<bool> library_queued{false};
// Bumped whenever the titledb index is installed or dropped. A walk records the
// generation it started with and only clears library_stale if the dump did not
// land underneath it; otherwise the enrichment would be silently skipped and the
// installed titles would keep their filename-derived names until the next walk.
static std::atomic<unsigned long long> metadata_generation{0};
// Signalled as soon as a walk publishes anything, so the first request can wait
// for the cheap stat pass instead of sleeping and hoping.
static std::mutex library_publish_lock;
static std::condition_variable library_publish_cv;
static json known_titles=json::object();
static std::map<std::string,std::pair<std::string,json>> library_files;
static bool library_cache_available=false;
// Diagnostics for the installed-games scan: how long the last walk took, how many
// packages had to be inspected, and how long the last request waited for a scan.
// These are the numbers that say whether a slow catalogue is the scan itself or
// the page waiting behind another scan.
static std::atomic<long long> library_scan_ms{0};
static std::atomic<long long> library_wait_ms{0};
static std::atomic<size_t> library_scan_files{0},library_scan_inspected{0};
static void library_request_scan();   // defined with the walk worker below
static void library_reenrich_published();
struct LocalFile {std::string path,canonical;dev_t device;ino_t inode;off_t size;time_t modified;bool validated=true;};
static std::map<std::string,LocalFile> local_files;
static json lan_urls=json::array();
static std::atomic<bool> metadata_refresh_running{false};
static std::string metadata_error;          // guarded by metadata_swap_lock
static std::string metadata_region,metadata_language;  // guarded by metadata_swap_lock
static std::thread metadata_refresh_thread;
static std::thread metadata_startup_thread;   // streams the saved titledb at boot

static void migrate_data(const std::string& legacy) {
    struct stat current{};if(lstat(data_dir.c_str(),&current)==0) return;
    if(errno!=ENOENT) throw std::runtime_error("Cannot inspect PSFoil data directory");
    if(lstat(legacy.c_str(),&current)!=0) {if(errno==ENOENT) return;throw std::runtime_error("Cannot inspect previous payload data");}
    if(!S_ISDIR(current.st_mode)||rename(legacy.c_str(),data_dir.c_str())!=0) throw std::runtime_error("Cannot migrate previous payload data; existing settings preserved");
}

static std::string random_hex(size_t n) {
    std::vector<unsigned char> b(n);
    if(RAND_bytes(b.data(),static_cast<int>(n))!=1) throw std::runtime_error("Random source unavailable");
    static const char* digits="0123456789abcdef";
    std::string out;
    for(auto c:b) { out+=digits[c>>4]; out+=digits[c&15]; }
    return out;
}
static json read_json(const std::string& path) {
    std::ifstream f(path); if(!f) throw std::runtime_error("Cannot read "+path);
    return json::parse(f);
}
static void write_settings_file(const std::string& path,const json& value) {
    const auto temp=path+".tmp";
    const std::string bytes=value.dump(2);
    FILE* f=fopen(temp.c_str(),"wb");
    if(!f) throw std::runtime_error("Cannot save settings");
    if(chmod(temp.c_str(),0600)!=0) { fclose(f); unlink(temp.c_str()); throw std::runtime_error("Cannot protect settings"); }
    bool ok=fwrite(bytes.data(),1,bytes.size(),f)==bytes.size();
    if(ok) ok=fflush(f)==0 && fsync(fileno(f))==0;
    if(fclose(f)!=0) ok=false;
    if(!ok || rename(temp.c_str(),path.c_str())!=0) { unlink(temp.c_str()); throw std::runtime_error("Cannot commit settings"); }
}
static void save_settings(const json& value) {
    write_settings_file(data_dir+"/settings.json",value);
    try {write_settings_file(data_dir+"/settings.json.bak",value);}
    catch(const std::exception& e) {notify(std::string("PSFoil settings backup: ")+e.what());}
}
static void load_settings() {
    const auto path=data_dir+"/settings.json";
    // Open directly: an access() probe must never cause existing settings to be replaced.
    errno=0;FILE* probe=fopen(path.c_str(),"rb");const int error=errno;
    if(probe) fclose(probe);
    try {
        if(!probe) throw std::runtime_error("Cannot open settings");
        auto value=read_json(path);
        if(!value.is_object()||!value.contains("stores")||!value["stores"].is_array()) throw std::runtime_error("Invalid settings");
        settings=std::move(value);
        try {write_settings_file(path+".bak",settings);} catch(const std::exception& e) {notify(std::string("PSFoil settings backup: ")+e.what());}
        return;
    } catch(...) {
        try {
            auto backup=read_json(path+".bak");
            if(!backup.is_object()||!backup.contains("stores")||!backup["stores"].is_array()) throw std::runtime_error("Invalid backup");
            settings=std::move(backup);
            notify("PSFoil recovered saved settings from backup");return;
        } catch(...) {}
        if(probe||error!=ENOENT) throw std::runtime_error("Cannot load "+path+" or its backup; existing settings have been preserved");
        // Leave defaults in memory until the user explicitly saves them.
    }
}
static std::string text(const json& j,const char* field,const std::string& fallback="") {
    return j.contains(field) && j[field].is_string()?j[field].get<std::string>():fallback;
}
struct Url { std::string origin,path; };
static Url parse_url(const std::string& value) {
    std::smatch m;
    static const std::regex pattern(R"(^(https?://[A-Za-z0-9.\-]+(?::[0-9]{1,5})?)(/[^\r\n#]*)?$)");
    if(value.size()>2048 || !std::regex_match(value,m,pattern)) throw std::runtime_error("Use an HTTP/HTTPS URL without credentials, query-only paths, or fragments");
    return {m[1],m[2].matched?m[2].str():"/"};
}
static json fetch_json(const std::string& url,const json& store=json::object()) {
    auto u=parse_url(url);
    httplib::Client client(u.origin);
    client.set_connection_timeout(8); client.set_read_timeout(25); client.set_write_timeout(15);
    client.set_follow_location(false);
#ifdef PSFOIL_PS5
    client.set_ca_cert_path("/system/common/cert/CA_LIST.cer");
#endif
    client.enable_server_certificate_verification(true);
    const auto username=text(store,"username"),password=text(store,"password");
    if(!username.empty()) client.set_basic_auth(username,password);
    std::string body;
    bool oversized=false;
    const auto result=client.Get(u.path,httplib::Headers{{"Accept","application/json"}},
        [&](const char* p,size_t n) {
            if(quit_requested) return false;
            if(n>CATALOG_LIMIT-body.size()) {oversized=true;return false;}
            body.append(p,n); return true;
        });
    if(oversized) throw std::runtime_error("Catalogue exceeds 48 MiB limit");
    if(!result) throw std::runtime_error("Store connection failed: "+httplib::to_string(result.error()));
    if(result->status==401 || result->status==403) throw std::runtime_error("Store rejected these credentials or account permissions");
    if(result->status!=200) throw std::runtime_error("Store returned HTTP "+std::to_string(result->status));
    if(body.compare(0,7,"TINFOIL")==0) throw std::runtime_error("Encrypted Tinfoil catalogue unsupported. For Ownfoil, select Ownfoil API as the store type.");
    auto parsed=json::parse(body,nullptr,false);
    if(parsed.is_discarded()) throw std::runtime_error("Store did not return a JSON catalogue");
    if(parsed.contains("errors") || parsed.contains("error")) throw std::runtime_error("Store returned a catalogue/API error; check type and permissions");
    return parsed;
}
static std::string encode(const std::string& s) {
    static const char* h="0123456789ABCDEF"; std::string out;
    for(unsigned char c:s) {
        if(std::isalnum(c)||c=='-'||c=='_'||c=='.'||c=='~') out+=c;
        else {out+='%';out+=h[c>>4];out+=h[c&15];}
    } return out;
}
static std::string decode(const std::string& s) {
    std::string out;
    for(size_t i=0;i<s.size();i++) {
        if(s[i]=='%' && i+2<s.size() && std::isxdigit(static_cast<unsigned char>(s[i+1])) && std::isxdigit(static_cast<unsigned char>(s[i+2]))) {
            auto c=static_cast<char>(std::stoul(s.substr(i+1,2),nullptr,16));out+=static_cast<unsigned char>(c)<32?' ':c;i+=2;
        } else out+=s[i];
    }return out;
}
static std::string resolve_url(const std::string& base,std::string relative) {
    relative=relative.substr(0,relative.find('#'));
    if(relative.rfind("http://",0)==0||relative.rfind("https://",0)==0) {parse_url(relative);return relative;}
    auto url=parse_url(base);
    if(relative.rfind("//",0)==0) throw std::runtime_error("Scheme-relative download URLs are unsupported");
    return url.origin+(!relative.empty()&&relative[0]=='/'?relative:url.path.substr(0,url.path.find_last_of('/')+1)+relative);
}
static std::string entry_id(const std::string& value) {
    unsigned char hash[EVP_MAX_MD_SIZE];unsigned n=0;
    if(EVP_Digest(value.data(),value.size(),hash,&n,EVP_sha256(),nullptr)!=1) throw std::runtime_error("Cannot identify download");
    static const char* chars="0123456789abcdef";std::string id;for(size_t i=0;i<12;i++){id+=chars[hash[i]>>4];id+=chars[hash[i]&15];}return id;
}
static json public_settings() {
    std::lock_guard<std::mutex> g(settings_lock);
    auto result=settings;
    for(auto& store:result["stores"]) { store["hasPassword"]=!text(store,"password").empty();store.erase("password"); }
    return result;
}
static void reply(httplib::Response& res,const json& value,int status=200) {
    res.status=status;res.set_content(value.dump(),"application/json");
}
static bool trusted_request(const httplib::Request& req) {
    auto host=req.get_header_value("Host");
    if(!hosts.count(host)) return false;
    auto origin=req.get_header_value("Origin");
    return origin.empty() || origin=="http://"+host;
}
static json paths() {
    const char* override=getenv("PSFOIL_PROSPERO_CONFIG");
    const std::string path=override?override:"/data/prosperoeden/config/prosperoeden.json";
    try {
        auto config=read_json(path); auto root=text(config,"game_files");
        if(root.empty()||root[0]!='/'||root.find("/../")!=std::string::npos) throw std::runtime_error("game_files must be an absolute console path");
        while(root.size()>1 && root.back()=='/') root.pop_back();
        std::string destination=root;bool split=true;
        {std::lock_guard<std::mutex> guard(settings_lock);auto custom=text(settings,"downloadDirectory");if(!custom.empty()) destination=custom;split=settings.value("splitDownloads",true);}
        return {{"config",path},{"root",root},{"roms",root+"/roms"},{"updates",root+"/updates"},
            {"downloadRoot",destination},{"downloadRoms",destination+(split?"/roms":"")},{"downloadUpdates",destination+(split?"/updates":"")},{"splitDownloads",split},
            {"work",root+"/.psfoil"},{"keys",root+"/keys/prod.keys"}};
    } catch(const std::exception& e) {return {{"config",path},{"error",e.what()}};}
}
// Cheap enough to call on the request path: one pointer copy and two atomics.
static std::shared_ptr<const MetadataIndex> metadata_snapshot() {
    std::lock_guard<std::mutex> g(metadata_swap_lock);
    return metadata_index;
}
static json metadata_status() {
    std::string error,region,language;
    {std::lock_guard<std::mutex> g(metadata_swap_lock);error=metadata_error;region=metadata_region;language=metadata_language;}
    const bool loaded=metadata_loaded.load();
    return {{"loaded",loaded},{"loading",metadata_loading.load()||metadata_refresh_running.load()},
        // While the dump is parsing, report how many titles have been read so far.
        {"titles",loaded?metadata_titles.load():metadata_parse_count.load()},
        {"error",error},{"region",region},{"language",language}};
}
// Copy one title's metadata out of a snapshot. The caller keeps the snapshot
// alive for the copy, so no pointer into the index ever escapes the lock.
static bool metadata_lookup(const std::shared_ptr<const MetadataIndex>& snapshot,const std::string& id,json& out) {
    if(!snapshot) return false;
    const auto found=snapshot->find(id);
    if(found==snapshot->end()) return false;
    out=*found;return true;
}
static void install_metadata(std::shared_ptr<const MetadataIndex> next,const std::string& region,const std::string& language) {
    if(!next||!next->is_object()||next->empty()) throw std::runtime_error("No title IDs found in titledb");
    if(!region.empty()) {
        std::lock_guard<std::mutex> g(settings_lock);
        if(region!=text(settings,"region")||language!=text(settings,"language")) throw std::runtime_error("Metadata region changed; refresh again");
    }
    const auto titles=next->size();
    std::shared_ptr<const MetadataIndex> previous;
    {
        std::lock_guard<std::mutex> g(metadata_swap_lock);
        previous=std::move(metadata_index);
        metadata_index=std::move(next);
        metadata_error.clear();metadata_region=region;metadata_language=language;
    }
    metadata_titles=titles;
    metadata_loaded=true;
    metadata_generation.fetch_add(1);
    // Metadata arrival must not cause another filesystem walk. Apply it directly
    // to the immutable published library while the page keeps using its current
    // filename/cache entries.
    library_reenrich_published();
    // `previous` is released here, after the lock, so the old index is destroyed
    // off the request path instead of under the swap lock.
}
static void clear_metadata() {
    std::shared_ptr<const MetadataIndex> previous;
    {std::lock_guard<std::mutex> g(metadata_swap_lock);previous=std::move(metadata_index);metadata_index.reset();}
    metadata_loaded=false;metadata_titles=0;
    metadata_generation.fetch_add(1);
    if(library_has_snapshot.load()) {
        library_reenrich_published();
        library_stale=false;
    } else library_stale=true;
}
static std::string upper(std::string s) {
    std::transform(s.begin(),s.end(),s.begin(),[](unsigned char c){return std::toupper(c);});return s;
}
static std::string image_mime(const std::string& bytes) {
    if(bytes.compare(0,8,"\x89PNG\r\n\x1a\n",8)==0) return "image/png";
    if(bytes.size()>=3 && static_cast<unsigned char>(bytes[0])==255 && static_cast<unsigned char>(bytes[1])==216 && static_cast<unsigned char>(bytes[2])==255) return "image/jpeg";
    if(bytes.size()>=12 && bytes.compare(0,4,"RIFF")==0 && bytes.compare(8,4,"WEBP")==0) return "image/webp";
    return "";
}
static bool cached_artwork(const std::string& id,httplib::Response& res) {
    const auto path=data_dir+"/artwork/"+upper(id)+".img";
    std::ifstream f(path,std::ios::binary);
    if(!f) return false;
    f.seekg(0,std::ios::end);auto length=f.tellg();if(length<0||length>5*1024*1024) {f.close();unlink(path.c_str());return false;}f.seekg(0);
    std::string bytes(static_cast<size_t>(length),'\0');f.read(bytes.data(),bytes.size());
    auto mime=image_mime(bytes);if(!f||mime.empty()) {f.close();unlink(path.c_str());return false;}
    // set_header appends to the server's default headers, so drop the default
    // no-store first; otherwise the browser refuses to cache the warmed image.
    res.headers.erase("Cache-Control");
    res.set_header("Cache-Control","private, max-age=86400");res.set_content(std::move(bytes),mime);return true;
}
static void cache_artwork(const std::string& id,const std::string& bytes) {
    const auto folder=data_dir+"/artwork";if(mkdir(folder.c_str(),0700)!=0&&errno!=EEXIST) return;
    const auto path=folder+"/"+upper(id)+".img",temp=path+"."+random_hex(4)+".tmp";
    std::ofstream f(temp,std::ios::binary);f.write(bytes.data(),bytes.size());f.close();
    if(!f||rename(temp.c_str(),path.c_str())!=0) unlink(temp.c_str());
}
// Artwork is warmed off the request thread. A catalogue response must never wait
// on a slow store or CDN, and a blocked upstream must never exhaust the server's
// worker pool while the browser is waiting for a catalogue.
struct ArtworkJob {std::string store,title;};
struct ArtworkSource {Url url;std::string username,password;};
static std::mutex artwork_job_lock;
static std::condition_variable artwork_job_cv;
static std::deque<ArtworkJob> artwork_jobs;
static std::set<std::string> artwork_pending;
static std::map<std::string,std::chrono::steady_clock::time_point> artwork_attempted;
static std::vector<std::thread> artwork_workers;
static std::atomic<bool> artwork_stop{false};
static std::set<std::string> artwork_source_cache_loaded;
static std::string artwork_key(const ArtworkJob& job) {return job.store+"|"+job.title;}
static std::vector<ArtworkSource> artwork_sources(const ArtworkJob& job) {
    std::vector<ArtworkSource> sources;
    json record;
    if(metadata_lookup(metadata_snapshot(),job.title,record)) {
        const auto source=text(record,"iconUrl");
        if(!source.empty()) {try {auto parsed=parse_url(source);if(parsed.origin.rfind("https://",0)==0) sources.push_back({parsed,"",""});} catch(...) {}}
    }
    json stores;{std::lock_guard<std::mutex> guard(settings_lock);stores=settings["stores"];}
    for(const auto& store:stores) {
        const auto store_id=text(store,"id");if(!job.store.empty()&&store_id!=job.store) continue;
        bool load_sidecar=false;
        {std::lock_guard<std::mutex> guard(artwork_lock);load_sidecar=artwork_source_cache_loaded.insert(store_id).second;}
        if(load_sidecar) try {
            auto saved=read_json(data_dir+"/artwork-sources-"+store_id+".json");
            if(saved.is_object()) {std::lock_guard<std::mutex> guard(artwork_lock);for(auto it=saved.begin();it!=saved.end();++it) if(it.value().is_string()) store_artwork[store_id][it.key()]=it.value().get<std::string>();}
        } catch(...) {}
        std::string relative;
        {std::lock_guard<std::mutex> guard(artwork_lock);auto found=store_artwork.find(store_id);if(found!=store_artwork.end()) {auto artwork=found->second.find(job.title);if(artwork!=found->second.end()) relative=artwork->second;}}
        if(relative.empty()) continue;
        try {const auto origin=parse_url(text(store,"url")).origin;auto parsed=parse_url(relative[0]=='/'?origin+relative:relative);
            if(parsed.origin!=origin&&parsed.origin.rfind("https://",0)!=0) continue;
            sources.push_back({parsed,parsed.origin==origin?text(store,"username"):"",parsed.origin==origin?text(store,"password"):""});
        } catch(...) {}
    }
    return sources;
}
// 1 = cached, 0 = upstream failed, -1 = no source known yet (metadata or
// store artwork still loading). The distinction matters: a "no source yet"
// result must not sit in the retry throttle, or the page would wait a full
// minute before its next request could start a download.
static int artwork_download(const ArtworkJob& job) {
    const auto sources=artwork_sources(job);if(sources.empty()) return -1;
    for(const auto& source:sources) {
        httplib::Client client(source.url.origin);
        client.set_connection_timeout(8);client.set_read_timeout(20);
        client.set_follow_location(true);
#ifdef PSFOIL_PS5
        client.set_ca_cert_path("/system/common/cert/CA_LIST.cer");
#endif
        client.enable_server_certificate_verification(true);
        if(!source.username.empty()) client.set_basic_auth(source.username,source.password);
        std::string bytes;
        auto result=client.Get(source.url.path,[&](const char* p,size_t n){if(quit_requested||n>5*1024*1024-bytes.size()) return false;bytes.append(p,n);return true;});
        if(result&&result->status==200&&image_mime(bytes)!="") {cache_artwork(job.title,bytes);return 1;}
    }
    return 0;
}
static void artwork_worker_main() {
    while(true) {
        ArtworkJob job;
        {std::unique_lock<std::mutex> lock(artwork_job_lock);
            artwork_job_cv.wait(lock,[]{return artwork_stop.load()||!artwork_jobs.empty();});
            if(artwork_stop) return;
            job=std::move(artwork_jobs.front());artwork_jobs.pop_front();}
        int outcome=-1;try {outcome=artwork_download(job);} catch(...) {}
        {std::lock_guard<std::mutex> lock(artwork_job_lock);
            artwork_pending.erase(artwork_key(job));
            if(outcome<0) artwork_attempted.erase(artwork_key(job));}
    }
}
static void artwork_enqueue(const std::string& title,const std::string& store="") {
    const ArtworkJob job{store,title};const auto key=artwork_key(job);
    {std::lock_guard<std::mutex> lock(artwork_job_lock);
        if(artwork_pending.count(key)) return;
        const auto now=std::chrono::steady_clock::now();auto attempted=artwork_attempted.find(key);
        if(attempted!=artwork_attempted.end()&&now-attempted->second<std::chrono::seconds(60)) return;
        if(artwork_attempted.size()>4096) artwork_attempted.clear();
        artwork_attempted[key]=now;artwork_pending.insert(key);artwork_jobs.push_back(job);}
    artwork_job_cv.notify_one();
}
// Four workers keep a 13-tile catalogue warm inside the page's retry window.
static void artwork_start() {for(int i=0;i<4;i++) artwork_workers.emplace_back(artwork_worker_main);}
static void artwork_shutdown() {
    {std::lock_guard<std::mutex> lock(artwork_job_lock);artwork_stop=true;}
    artwork_job_cv.notify_all();
    for(auto& worker:artwork_workers) if(worker.joinable()) worker.join();
    artwork_workers.clear();
}
// Applies whatever title metadata is available right now. A null snapshot means
// the titledb dump is still loading, so the item keeps its filename-derived name
// and the page fills the title in when the dump lands.
// `titles` is the store-catalogue title map copied under library_lock, so the
// enrichment runs without holding the lock while the scan builds its response.
static void enrich_local(json& item,const std::shared_ptr<const MetadataIndex>& snapshot,const json& titles) {
    const auto id=text(item,"titleId");
    // Filename-derived records are the base identity. Persisted/package/store
    // cache data may improve that label immediately, while the current titledb
    // snapshot is authoritative and is therefore applied last.
    if(titles.contains(id)) item["name"]=text(titles,id.c_str());
    json record;
    if(metadata_lookup(snapshot,id,record)) {
        item["metadata"]=record;
        item["name"]=text(record,"name",text(item,"name"));
        item["metadata"]["sourceIconUrl"]=text(record,"iconUrl");
        item["metadata"]["iconUrl"]="/api/artwork/"+id;
    }
    // A package that has not been inspected yet has no title ID, so it gets no
    // artwork URL instead of a route that would 404 on every retry.
    if(!id.empty()) item["artworkUrl"]="/api/artwork/"+id;
}
static void library_reenrich_published() {
    const auto snapshot=metadata_snapshot();
    std::shared_ptr<const json> source;
    json titles;
    {
        std::lock_guard<std::mutex> guard(library_lock);
        source=library_published;
        titles=known_titles;
    }
    if(!source) return;
    json next=*source;
    for(auto& item:next["items"]) enrich_local(item,snapshot,titles);
    next["metadataReady"]=metadata_loaded.load();
    {
        std::lock_guard<std::mutex> guard(library_lock);
        if(library_published==source) library_published=std::make_shared<const json>(std::move(next));
    }
}
// The per-file inspection results are cached on disk as well as in memory, so a
// payload restart re-reads only the directory listing and stat() stamps instead
// of re-opening and parsing every installed package. Invalidated by size, mtime
// or a change to prod.keys.
static bool library_cache_loaded=false;
static void load_library_cache_locked() {
    if(library_cache_loaded) return;
    library_cache_loaded=true;
    try {
        auto saved=read_json(data_dir+"/library-cache.json");
        if(!saved.is_object()||saved.value("version",0)!=1) return;
        const auto& files=saved["files"];
        if(!files.is_object()) return;
        library_cache_available=true;
        for(auto entry=files.begin();entry!=files.end();++entry) {
            const auto& value=entry.value();
            if(!value.is_object()) continue;
            const auto stamp=text(value,"stamp");
            if(stamp.empty()||!value.contains("records")||!value["records"].is_array()) continue;
            library_files[entry.key()]={stamp,value["records"]};
        }
    } catch(...) {}
}
static void save_library_cache_locked() {
    json files=json::object();
    for(const auto& entry:library_files) files[entry.first]={{"stamp",entry.second.first},{"records",entry.second.second}};
    const auto path=data_dir+"/library-cache.json";
    const std::string bytes=json({{"version",1},{"files",std::move(files)}}).dump();
    std::ofstream f(path+".tmp",std::ios::binary|std::ios::trunc);
    if(!f) return;
    f.write(bytes.data(),static_cast<std::streamsize>(bytes.size()));f.close();
    if(!f||rename((path+".tmp").c_str(),path.c_str())!=0) unlink((path+".tmp").c_str());
}
// Restore the last complete library response without touching game storage.
// This is the normal startup path when the console has not changed since the
// previous run. A filesystem reconciliation remains available through the
// explicit Refresh button and after mutations, but it must not make a cached
// library look busy on every launch.
static bool library_restore_cache() {
    const auto snapshot=metadata_snapshot();
    std::lock_guard<std::mutex> guard(library_lock);
    load_library_cache_locked();
    if(!library_cache_available) return false;
    json titles=known_titles,items=json::array();
    local_files.clear();
    for(const auto& entry:library_files) {
        const auto file_id=entry_id(entry.first);
        std::string path=entry.first;
        off_t cached_size=-1;
        for(auto item:entry.second.second) {
            if(cached_size<0&&entry.second.first.rfind("download:",0)!=0&&item.contains("size")&&item["size"].is_number())
                cached_size=static_cast<off_t>(item["size"].get<uint64_t>());
            item["fileId"]=file_id;
            enrich_local(item,snapshot,titles);
            items.push_back(std::move(item));
        }
        local_files[file_id]={path,"",0,0,cached_size,0,false};
    }
    library_published=std::make_shared<const json>(json{
        {"items",std::move(items)}, {"warnings",json::array()}, {"type","installed"},
        {"name","Installed games"}, {"metadataReady",metadata_loaded.load()},
        {"scanMs",0}, {"metadataMs",0}, {"inspectMs",0}, {"files",library_files.size()},
        {"inspected",0}, {"cachedScan",true}, {"scanning",false}, {"cacheOnly",true}});
    library_stale=false;
    library_has_snapshot=true;
    return true;
}
// Publish completed downloads directly into the installed snapshot. The output
// path and title identity are already known when package verification completes,
// so waiting for a storage walk here would only delay a file that is already
// ready to display.
static void library_merge_completed_downloads() {
    const auto jobs=download_list();
    const auto snapshot=metadata_snapshot();
    std::lock_guard<std::mutex> guard(library_lock);
    if(!library_published) return;
    auto next=*library_published;
    bool changed=false;
    for(const auto& job:jobs) {
        if(text(job,"status")!="completed") continue;
        const auto path=text(job,"destination"),app_id=upper(text(job,"titleId"));
        if(path.empty()||app_id.size()!=16||!library_published) continue;
        const auto file_id=entry_id(path);
        bool present=false;
        for(const auto& item:next["items"]) if(text(item,"fileId")==file_id) {present=true;break;}
        if(present) continue;
        const auto kind=text(job,"kind","BASE");
        auto base_id=app_id;
        try {
            const auto number=std::stoull(app_id,nullptr,16);
            std::ostringstream formatted;formatted<<std::uppercase<<std::hex<<std::setw(16)<<std::setfill('0')<<(number&~uint64_t(0x1fff));
            base_id=formatted.str();
        } catch(...) {}
        const auto dot=path.find_last_of('.');
        const auto format=dot==std::string::npos?"":upper(path.substr(dot+1));
        json item={{"titleId",base_id},{"appId",app_id},{"kind",kind},{"version",job.value("version",0)},
            {"name",text(job,"name","Game")},{"size",job.value("received",json(nullptr))},{"path",path},
            {"format",format}};
        enrich_local(item,snapshot,known_titles);
        item["fileId"]=file_id;
        next["items"].push_back(std::move(item));
        library_files[path]={"download:"+text(job,"id"),json::array({next["items"].back()})};
        const auto size=next["items"].back().value("size",json(nullptr));
        // `received` is the source/download size, not necessarily the final
        // published file size (conversion and repackaging can change it).
        local_files[file_id]={path,"",0,0,-1,0,false};
        changed=true;
    }
    if(!changed) return;
    next["files"]=library_files.size();next["cachedScan"]=true;next["cacheOnly"]=true;
    library_published=std::make_shared<const json>(std::move(next));
    library_has_snapshot=true;library_stale=false;
    save_library_cache_locked();
}
struct LibraryFilename {
    std::string label,ext,title_id,base_id,kind;
};
static bool library_filename(const std::string& name,LibraryFilename& out) {
    if(name.size()<4) return false;
    out.ext=upper(name.substr(name.size()-4));
    if(out.ext!=".NSP"&&out.ext!=".XCI"&&out.ext!=".NSZ") return false;
    const auto decoded=decode(name.substr(0,name.size()-4));
    static const std::regex title_pattern(R"(\[([0-9A-Fa-f]{16})\])");
    std::smatch title_match;
    if(std::regex_search(decoded,title_match,title_pattern)) {
        out.title_id=upper(title_match[1].str());
        const auto number=std::stoull(out.title_id,nullptr,16);
        out.kind=(number&0xfff)==0x800?"UPDATE":(number&0x1fff)?"DLC":"BASE";
        std::ostringstream formatted;formatted<<std::uppercase<<std::hex<<std::setw(16)<<std::setfill('0')<<(number&~uint64_t(0x1fff));
        out.base_id=formatted.str();
    }
    out.label=decoded;const auto bracket=out.label.find('[');if(bracket!=std::string::npos) out.label.resize(bracket);
    while(!out.label.empty()&&out.label.back()==' ') out.label.pop_back();
    if(out.label.empty()) out.label=name;
    return true;
}
// Walk the configured roots without opening any package. A valid cached record
// wins; otherwise the filename is the fallback identity. Package inspection is
// deliberately not part of listing installed games: it can require many slow
// random reads from console storage. Titledb enrichment is applied from the
// immutable metadata snapshot and a later background scan republishes names
// when that snapshot changes.
static json library_scan() {
    std::lock_guard<std::mutex> scan(library_scan_lock);
    struct Scanning {~Scanning(){library_scanning=false;}} scanning_marker;library_scanning=true;
    library_queued=false;
    const auto scan_started=std::chrono::steady_clock::now();
    // The dump generation this walk enriches with. If the titledb lands while the
    // walk is running, the walk's result is already out of date and must not clear
    // the stale flag, or the installed titles would never pick up the new names.
    const auto generation=metadata_generation.load();
    // Reading the metadata snapshot is a pointer copy, so the walk never waits on
    // the titledb import. While the dump is still loading the titles come back
    // without metadata and the page fills them in once it lands.
    const auto metadata_started=std::chrono::steady_clock::now();
    const auto snapshot=metadata_snapshot();
    const bool metadata_ready=metadata_loaded.load();
    const auto metadata_ms=static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-metadata_started).count());
    std::string keys_path;
    struct Candidate {std::string path,canonical,label,stamp,ext,title_id,base_id,kind;uint64_t size;dev_t device;ino_t inode;time_t modified;};
    std::vector<Candidate> candidates;json warnings=json::array();
    std::set<std::string> visited,seen_files;
    std::map<std::string,std::pair<std::string,json>> records,remaining_cache;
    long long directory_ms=0,stat_ms=0;
    size_t filename_entries=0;
    json titles;
    {
        std::lock_guard<std::mutex> guard(library_lock);
        load_library_cache_locked();
        remaining_cache=library_files;
        titles=known_titles;
    }
    // Build snapshots from path-keyed records so cached entries can be published
    // before stat() has supplied device/inode values. File IDs stay stable when
    // the filesystem walk later replaces those cached entries.
    auto make_response=[&](bool scanning,bool include_remaining) {
        auto current=records;
        if(include_remaining) for(const auto& entry:remaining_cache) current.emplace(entry);
        json items=json::array();
        for(const auto& entry:current) {
            const auto file_id=entry_id(entry.first);
            for(auto item:entry.second.second) {
                item["fileId"]=file_id;enrich_local(item,snapshot,titles);items.push_back(std::move(item));
            }
        }
        const auto scan_ms=static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-scan_started).count());
        return json{{"items",items},{"warnings",warnings},{"type","installed"},{"name","Installed games"},
            {"metadataReady",metadata_ready},{"scanMs",scan_ms},{"metadataMs",metadata_ms},{"inspectMs",0},
            {"directoryMs",directory_ms},{"statMs",stat_ms},{"filenameEntries",filename_entries},
            {"files",current.size()},{"inspected",0},{"cachedScan",include_remaining},{"scanning",scanning}};
    };
    auto publish=[&](bool scanning,bool include_remaining) {
        auto response=make_response(scanning,include_remaining);
        {
            std::lock_guard<std::mutex> guard(library_lock);
            library_published=std::make_shared<const json>(std::move(response));
            library_has_snapshot=true;
        }
        library_publish_cv.notify_all();
    };
    // A previous scan's cache is useful immediately, even before the first
    // config read or filesystem operation. The background walk will replace or
    // remove stale entries.
    publish(true,true);
    const auto locations=paths();if(locations.contains("error")) throw std::runtime_error(text(locations,"error"));
    keys_path=text(locations,"keys");
    auto publish_filename=[&](const std::string& folder,const std::string& name) {
        LibraryFilename info;if(!library_filename(name,info)) return;
        const auto path=folder+"/"+name;
        if(records.count(path)) return;
        auto cached=remaining_cache.find(path);
        if(cached!=remaining_cache.end()) records[path]=cached->second;
        else {
            records[path]={"filename",json::array({{{"titleId",info.base_id},{"appId",info.title_id},{"kind",info.kind.empty()?"BASE":info.kind},{"version",0},
                {"name",info.label},{"size",nullptr},{"path",path},{"format",info.ext.substr(1)}}})};
            ++filename_entries;
        }
        remaining_cache.erase(path);
        publish(true,true);
    };
    std::function<void(const std::string&,int)> walk=[&](const std::string& folder,int depth) {
        if(depth>4||quit_requested||!visited.insert(folder).second) return;
        const auto directory_started=std::chrono::steady_clock::now();
        DIR* directory=opendir(folder.c_str());if(!directory) {if(errno!=ENOENT) warnings.push_back("Cannot read directory: "+folder);return;}
        std::vector<std::string> names;
        while(auto* entry=readdir(directory)) {
            if(std::string(entry->d_name)==".psfoil-downloads"||entry->d_name[0]=='.') continue;
            names.emplace_back(entry->d_name);
            // readdir() already gave us enough information to show a filename.
            // Publish before lstat(), which is the slow operation on USB storage.
            publish_filename(folder,names.back());
        }
        closedir(directory);
        directory_ms+=static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-directory_started).count());
        for(const auto& name:names) {
            if(quit_requested) return;
            if(candidates.size()>=10000) {warnings.push_back("Library scan limit reached (10,000 files)");return;}
            const auto path=folder+"/"+name;struct stat st{};
            const auto stat_started=std::chrono::steady_clock::now();
            const auto stat_result=lstat(path.c_str(),&st);
            stat_ms+=static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-stat_started).count());
            if(stat_result!=0) continue;
            if(S_ISDIR(st.st_mode)) {records.erase(path);if(name!="keys") walk(path,depth+1);continue;}
            LibraryFilename info;
            if(!S_ISREG(st.st_mode)||!library_filename(name,info)||!seen_files.insert(path).second) {records.erase(path);continue;}
            // Do not call realpath() while listing. On PS5 storage it can trigger
            // a slow metadata walk for every file. Canonical-path validation is
            // retained in delete_installed(), where it protects the mutation.
            candidates.push_back({path,path,info.label,std::to_string(st.st_size)+":"+std::to_string(st.st_mtime)+":"+keys_path,info.ext,
                info.title_id,info.base_id,info.kind,static_cast<uint64_t>(st.st_size),st.st_dev,st.st_ino,st.st_mtime});
            const auto& candidate=candidates.back();
            auto cached=remaining_cache.find(candidate.path);
            if(cached!=remaining_cache.end()&&cached->second.first==candidate.stamp) records[candidate.path]=cached->second;
            else records[candidate.path]={candidate.stamp,json::array({{{"titleId",candidate.base_id},{"appId",candidate.title_id},{"kind",candidate.kind.empty()?"BASE":candidate.kind},{"version",0},
                {"name",candidate.label},{"size",candidate.size},{"path",candidate.path},{"format",candidate.ext.substr(1)}}})};
            remaining_cache.erase(candidate.path);
            // Publish each discovered filename. The browser can populate the list
            // while slower directories later in the tree are still being read.
            publish(true,true);
        }
    };
    walk(text(locations,"roms"),0);walk(text(locations,"updates"),0);
    walk(text(locations,"downloadRoms"),0);walk(text(locations,"downloadUpdates"),0);
    // Rebuilds local_files from the same candidates so delete/convert keep working.
    auto index_files=[&](const std::map<std::string,std::pair<std::string,json>>& records) {
        local_files.clear();
        for(const auto& candidate:candidates) {
            if(!records.count(candidate.path)) continue;
            const auto file_id=entry_id(candidate.path);
            local_files[file_id]={candidate.path,candidate.canonical,candidate.device,candidate.inode,static_cast<off_t>(candidate.size),candidate.modified};
        }
    };
    json result=make_response(false,false);
    json published;
    {
        std::lock_guard<std::mutex> guard(library_lock);
        library_files=records;
        save_library_cache_locked();
        index_files(records);
        library_scan_ms=result["scanMs"].get<long long>();
        library_scan_files=candidates.size();library_scan_inspected=0;
        library_published=std::make_shared<const json>(std::move(result));
        library_stale=false;
        library_has_snapshot=true;
        published=*library_published;
    }
    // Notify outside the lock so a waiting request is not woken into a blocked one.
    library_publish_cv.notify_all();
    // If titledb landed during this walk, enrich the just-published snapshot in
    // memory. Never repeat the filesystem scan for metadata-only changes.
    if(metadata_generation.load()!=generation) library_reenrich_published();
    return published;
}
// A single worker owns the walk so a request never performs one. Requests publish
// a scan request and read the published copy; the worker does the filesystem work.
static std::mutex library_job_lock;
static std::condition_variable library_job_cv;
static bool library_job_pending=false;
static std::thread library_worker_thread;
static std::atomic<bool> library_stop{false};
static void library_request_scan() {
    {std::lock_guard<std::mutex> guard(library_job_lock);library_job_pending=true;}
    library_stale=true;
    library_queued=true;
    library_job_cv.notify_one();
}
static void library_worker_main() {
    while(true) {
        {std::unique_lock<std::mutex> lock(library_job_lock);
            library_job_cv.wait(lock,[]{return library_stop.load()||library_job_pending;});
            if(library_stop) return;
            library_job_pending=false;}
        try {library_scan();} catch(...) {}
    }
}
static void library_start() {library_worker_thread=std::thread(library_worker_main);}
static void library_shutdown() {
    {std::lock_guard<std::mutex> guard(library_job_lock);library_stop=true;}
    library_job_cv.notify_all();
    if(library_worker_thread.joinable()) library_worker_thread.join();
}
// The published copy is returned at once so a request never waits for a walk. A
// stale or missing snapshot asks the worker for a walk and waits only briefly for
// the first published result, so the page lists titles without waiting for the
// package inspection to finish.
static json installed_games(bool force=false) {
    const auto request_started=std::chrono::steady_clock::now();
    if(force) {
        // Callers that need current file IDs (convert, explicit refresh)
        // run the walk in place; the request path never does.
        library_wait_ms=0;
        return library_scan();
    }
    // True while a walk is running, queued, or still owed because the titledb
    // landed after the last publish. The page polls while this is true, so it must
    // never report "done" for a copy that is about to be replaced.
    auto busy=[] {return library_scanning.load()||library_stale.load()||library_queued.load();};
    // A stale copy means the titledb landed or a file changed. Nothing else asks
    // for a walk in that case, so request one here or the stale flag would never
    // clear and the page would poll a scan that never runs.
    if(library_stale.load()&&!library_scanning.load()) library_request_scan();
    {
        std::lock_guard<std::mutex> guard(library_lock);
        if(library_published&&!library_stale.load()) {
            auto result=*library_published;
            result["scanning"]=busy();
            library_wait_ms=0;
            return result;
        }
        // A published copy always answers at once, even while a walk is still
        // running: the page gets the titles it already has and polls for the rest.
        if(library_published) {
            auto result=*library_published;
            result["cachedScan"]=true;result["scanning"]=true;
            library_wait_ms=0;
            return result;
        }
    }
    // Nothing published yet: ask for a walk and wait for the stat pass to publish,
    // which is cheap. The inspection pass is never waited for.
    if(!library_scanning.load()) library_request_scan();
    {
        std::unique_lock<std::mutex> wait(library_publish_lock);
        library_publish_cv.wait_for(wait,std::chrono::milliseconds(2000),[]{return library_has_snapshot.load()||quit_requested.load();});
    }
    library_wait_ms=static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-request_started).count());
    std::lock_guard<std::mutex> guard(library_lock);
    if(library_published) {
        auto result=*library_published;
        result["cachedScan"]=true;result["scanning"]=busy();
        return result;
    }
    return json{{"items",json::array()},{"warnings",json::array()},{"type","installed"},{"name","Installed games"},
        {"metadataReady",metadata_loaded.load()},{"scanMs",0},{"metadataMs",0},{"inspectMs",0},
        {"files",0},{"inspected",0},{"cachedScan",true},{"scanning",true}};
}
static json delete_installed(const json& value) {
    if(!value.value("confirmed",false)||!value.contains("fileIds")||!value["fileIds"].is_array()||value["fileIds"].empty()||value["fileIds"].size()>10000) throw std::runtime_error("Confirm the installed files to delete");
    // The client already has IDs from the published scan. Validate those files
    // directly; a full storage walk here made deleting one game wait minutes.
    std::lock_guard<std::mutex> guard(library_lock);
    std::map<std::string,LocalFile> selected;
    for(const auto& id:value["fileIds"]) {
        if(!id.is_string()) throw std::runtime_error("Invalid installed file ID");
        const auto file_id=id.get<std::string>();
        auto found=local_files.find(file_id);
        if(found==local_files.end()) {
            // A restored cache intentionally does not stat every game at boot.
            // Recover just the selected path now, then apply the same identity
            // checks used by a normal scanned entry.
            json cached;
            if(library_published) for(const auto& item:(*library_published)["items"])
                if(text(item,"fileId")==file_id) {cached=item;break;}
            const auto path=text(cached,"path");
            if(path.empty()) throw std::runtime_error("Installed file changed or is unavailable; refresh the library");
            struct stat current{};char canonical[PATH_MAX];
            if(lstat(path.c_str(),&current)!=0||!S_ISREG(current.st_mode)||!realpath(path.c_str(),canonical))
                throw std::runtime_error("Installed file changed; refresh the library");
            if(cached.contains("size")&&cached["size"].is_number()&&cached["size"].get<uint64_t>()!=static_cast<uint64_t>(current.st_size))
                throw std::runtime_error("Installed file changed; refresh the library");
            local_files[file_id]={path,canonical,current.st_dev,current.st_ino,current.st_size,current.st_mtime,true};
            found=local_files.find(file_id);
        }
        auto& f=found->second;struct stat st{};char canonical[PATH_MAX];
        if(!f.validated) {
            if(lstat(f.path.c_str(),&st)!=0||!S_ISREG(st.st_mode)||!realpath(f.path.c_str(),canonical))
                throw std::runtime_error("Installed file changed; refresh the library");
            if(f.size>=0&&st.st_size!=f.size) throw std::runtime_error("Installed file changed; refresh the library");
            f.canonical=canonical;f.device=st.st_dev;f.inode=st.st_ino;f.size=st.st_size;f.modified=st.st_mtime;f.validated=true;
        }
        if(!realpath(f.path.c_str(),canonical)||f.canonical!=canonical||lstat(f.path.c_str(),&st)!=0||!S_ISREG(st.st_mode)||st.st_dev!=f.device||st.st_ino!=f.inode||st.st_size!=f.size||st.st_mtime!=f.modified) throw std::runtime_error("Installed file changed; refresh the library");
        selected.emplace(found->first,f);
    }
    json deleted=json::array(),errors=json::array();std::set<std::string> deleted_ids;bool changed=false;
    for(const auto& entry:selected) {
        const auto& path=entry.second.path;
        if(unlink(path.c_str())!=0) errors.push_back({{"path",path},{"error","Cannot delete installed file"}});
        else {deleted.push_back(path);deleted_ids.insert(entry.first);library_files.erase(path);local_files.erase(entry.first);changed=true;}
    }
    // Keep the persisted scan cache in step with the deletion so a restart does not
    // try to re-inspect files that are gone.
    if(changed) {
        save_library_cache_locked();
        // Remove successful deletions from the response cache immediately so
        // the follow-up page load does not briefly show files that are gone.
        if(library_published) {
            auto published=*library_published;json items=json::array();
            for(const auto& item:published["items"])
                if(!deleted_ids.count(text(item,"fileId"))) items.push_back(item);
            published["items"]=std::move(items);published["files"]=library_files.size();
            library_published=std::make_shared<const json>(std::move(published));
        }
        // Reconcile the cache in the background; the delete request never waits
        // for the walk.
        library_request_scan();
    }
    return {{"deleted",deleted},{"errors",errors}};
}
static json convert_installed(const json& value) {
    if(!value.contains("fileIds")||!value["fileIds"].is_array()||value["fileIds"].empty()||value["fileIds"].size()>500) throw std::runtime_error("Choose between 1 and 500 NSZ files");
    const auto library=installed_games(true),locations=paths();std::lock_guard<std::mutex> guard(library_lock);
    std::map<std::string,json> items;std::map<std::string,std::string> batch_ids,base_paths;
    for(const auto& item:library["items"]) {items[text(item,"fileId")]=item;if(text(item,"kind")=="BASE"&&text(item,"format")!="NSZ") base_paths[text(item,"titleId")]=text(item,"path");}
    std::set<std::string> seen;std::vector<DownloadSource> jobs;json ids=json::array();
    for(const auto& id:value["fileIds"]) {
        if(!id.is_string()||!seen.insert(id.get<std::string>()).second) throw std::runtime_error("Invalid or duplicate installed file ID");
        auto found=local_files.find(id.get<std::string>());if(found==local_files.end()||text(items[id.get<std::string>()],"format")!="NSZ") throw std::runtime_error("Installed NSZ changed or is unavailable; refresh the library");
        const auto& file=found->second;const auto& item=items.at(id.get<std::string>());const auto game=text(item,"titleId");
        if(batch_ids[game].empty()) batch_ids[game]=random_hex(12);
        DownloadSource job;job.id=random_hex(12);job.name=text(item,"name");job.url="local:"+file.canonical;job.local_path=file.path;job.local_canonical=file.canonical;
        job.local_device=file.device;job.local_inode=file.inode;job.local_size=file.size;job.local_modified=file.modified;job.root=file.path.substr(0,file.path.find_last_of('/'));job.work=text(locations,"work");job.keys=text(locations,"keys");job.split=false;job.game_id=game;job.batch_id=batch_ids[game];job.batch_title=text(item,"name");job.batch_base=base_paths[game];
        ids.push_back(job.id);jobs.push_back(std::move(job));
    }
    download_enqueue_batch(jobs,"");return {{"ids",ids},{"games",batch_ids.size()}};
}
// SAX keeps only one upstream record at a time. The regional source is ~86 MiB;
// constructing its complete JSON DOM would need substantially more memory.
class TitleDbReader : public nlohmann::json_sax<json> {
    int depth=0;
    std::string field;
    json record=json::object();
public:
    json index=json::object();
    bool null() override {return true;}
    bool boolean(bool) override {return true;}
    bool number_integer(number_integer_t) override {return true;}
    bool number_unsigned(number_unsigned_t) override {return true;}
    bool number_float(number_float_t,const string_t&) override {return true;}
    bool string(string_t& value) override {
        if(quit_requested) return false;
        if(depth==2 && (field=="id"||field=="name"||field=="iconUrl"||field=="description"||field=="publisher")) record[field]=value;
        return true;
    }
    bool binary(binary_t&) override {return false;}
    bool start_object(std::size_t) override {++depth;if(depth==2) record=json::object();return depth<32;}
    bool key(string_t& value) override {if(depth==2) field=value;return true;}
    bool end_object() override {
        if(depth==2) {
            auto id=upper(text(record,"id"));
            if(id.size()==16&&id.find_first_not_of("0123456789ABCDEF")==std::string::npos) {
                record["id"]=id;index[id]=std::move(record);
                if((index.size()&0x7ff)==0) metadata_parse_count.store(index.size());
            }
        }
        --depth;return true;
    }
    bool start_array(std::size_t) override {++depth;return depth<32;}
    bool end_array() override {--depth;return true;}
    bool parse_error(std::size_t,const std::string&,const nlohmann::detail::exception&) override {return false;}
};
static std::string metadata_lite_path(const std::string& region,const std::string& language) {
    return data_dir+"/titledb-lite."+region+"."+language+".json";
}
static void save_metadata_lite(const json& index,const std::string& region,const std::string& language) {
    json lite=json::object();
    for(auto entry=index.begin();entry!=index.end();++entry) {
        const auto& record=entry.value();
        lite[entry.key()]={{"id",entry.key()},{"name",text(record,"name")},{"iconUrl",text(record,"iconUrl")}};
    }
    const auto path=metadata_lite_path(region,language),temp=path+".tmp";
    std::ofstream output(temp,std::ios::binary|std::ios::trunc);
    if(!output) return;
    output<<lite;output.close();
    if(!output||rename(temp.c_str(),path.c_str())!=0) unlink(temp.c_str());
}
// Downloads the titledb dump to `staging` and streams it into the index. The raw
// download is kept as the on-disk cache: re-serialising the parsed index would
// write another 86 MiB and force a second full parse on the next start.
static json fetch_metadata_index(const std::string& region,const std::string& language,const std::string& staging) {
    const std::string& path=staging;
    // The download is kept on success and renamed into place by the caller; only a
    // failed or unparsable download is removed.
    bool keep=false;
    struct Cleanup {const std::string& path;bool& keep;~Cleanup(){if(!keep) unlink(path.c_str());}} cleanup{path,keep};
    std::ofstream output(path,std::ios::binary|std::ios::trunc);
    if(!output) throw std::runtime_error("Cannot create metadata staging file");
    httplib::Client client("https://raw.githubusercontent.com");
    client.set_connection_timeout(10);client.set_read_timeout(30);client.set_follow_location(false);
#ifdef PSFOIL_PS5
    client.set_ca_cert_path("/system/common/cert/CA_LIST.cer");
#endif
    client.enable_server_certificate_verification(true);
    size_t bytes=0;
    const auto result=client.Get("/blawar/titledb/master/"+region+"."+language+".json",
        httplib::Headers{{"Accept","application/json"},{"Accept-Encoding","gzip"}},[&](const char* p,size_t n) {
            if(quit_requested) return false;
            if(n>256*1024*1024-bytes) return false;
            bytes+=n;output.write(p,static_cast<std::streamsize>(n));return static_cast<bool>(output);
        });
    output.close();
    if(!result) throw std::runtime_error("Metadata transfer failed: "+httplib::to_string(result.error()));
    if(result->status!=200) throw std::runtime_error("titledb region/language unavailable (HTTP "+std::to_string(result->status)+")");
    if(!output) throw std::runtime_error("Cannot write metadata staging file");
    std::ifstream input(path);TitleDbReader parser;metadata_parse_count.store(0);
    if(!json::sax_parse(input,&parser)||parser.index.empty()) throw std::runtime_error("Invalid titledb metadata");
    metadata_parse_count.store(parser.index.size());
    keep=true;
    return std::move(parser.index);
}
static void metadata_refresh_worker() {
    struct Running {~Running(){metadata_refresh_running=false;}} running;
    struct Loading {~Loading(){metadata_loading=false;}} loading;
    try {
        std::lock_guard<std::mutex> serial(metadata_refresh_lock);
        // The startup load may have finished while this request waited for the
        // lock; re-downloading 86 MiB then would be pure waste.
        if(metadata_loaded.load()) return;
        metadata_loading=true;
        const auto config=public_settings();const auto region=text(config,"region"),language=text(config,"language");
        const auto path=data_dir+"/titledb."+region+"."+language+".json",staging=path+".tmp";
        auto index=fetch_metadata_index(region,language,staging);
        save_metadata_lite(index,region,language);
        // install_metadata re-checks the region under the settings lock and throws
        // before publishing, so a region change cannot install the wrong dump.
        install_metadata(std::make_shared<const MetadataIndex>(std::move(index)),region,language);
        if(rename(staging.c_str(),path.c_str())!=0) throw std::runtime_error("Metadata loaded but disk cache could not be saved");
        {std::lock_guard<std::mutex> guard(metadata_swap_lock);metadata_error.clear();}
    } catch(const std::exception& e) {std::lock_guard<std::mutex> guard(metadata_swap_lock);metadata_error=e.what();}
}
// Network fetch only: no metadata, no cache. The result still carries sourceUrl so
// index_catalogue() can turn it into downloadable entry IDs.
static json fetch_catalogue(const json& store) {
    json result={{"items",json::array()},{"type",store["type"]},{"name",store["name"]}};
    const auto base=text(store,"url"), type=text(store,"type");
    if(type=="ownfoil") {
        auto origin=parse_url(base).origin;
        int page=1,total=0;
        do {
            const std::string query="{ apps(owned:true,pageSize:250,page:"+std::to_string(page)+") { total items { titleId appId appType appVersion displayVersion downloadUrl downloadSize downloadExtension title { name icon { url } banner { url } } } } }";
            auto response=fetch_json(origin+"/api/graphql?query="+encode(query),store);
            auto connection=response.at("data").at("apps");
            total=connection.at("total").get<int>();
            if(total>100000) throw std::runtime_error("Store catalogue exceeds 100,000 entries");
            const auto& items=connection.at("items");
            if(!items.is_array() || (items.empty() && static_cast<int>(result["items"].size())<total)) throw std::runtime_error("Store pagination did not make progress");
            for(auto item:items) {
                auto title=item.value("title",json::object());
                std::string artwork;
                if(title.is_object()) {
                    for(const auto* kind:{"icon","banner"}) {
                        if(title.contains(kind) && title[kind].is_object()) artwork=text(title[kind],"url");
                        if(!artwork.empty()) break;
                    }
                }
                const auto title_id=text(item,"titleId");
                if(!artwork.empty()) {
                    std::lock_guard<std::mutex> guard(artwork_lock);
                    store_artwork[text(store,"id")][title_id]=artwork;
                }
                result["items"].push_back({{"titleId",item["titleId"]},{"appId",item["appId"]},
                    {"kind",item["appType"]},{"version",item["appVersion"]},{"displayVersion",item["displayVersion"]},
                    {"name",title.is_object()?text(title,"name"):text(item,"appId")},
                    {"size",item["downloadSize"]},{"extension",item["downloadExtension"]},
                    {"sourceUrl",item["downloadUrl"].is_string()?resolve_url(base,item["downloadUrl"].get<std::string>()):""},
                    {"artworkUrl",artwork.empty()?"":"/api/stores/"+text(store,"id")+"/artwork/"+title_id}});
            }
            ++page;
        } while(static_cast<int>(result["items"].size())<total);
    } else {
        auto response=fetch_json(base,store);
        if(!response.contains("files")||!response["files"].is_array()) throw std::runtime_error("Tinfoil catalogue has no files array");
        if(response["files"].size()>100000) throw std::runtime_error("Store catalogue exceeds 100,000 entries");
        static const std::regex idpattern(R"(\[([0-9A-Fa-f]{16})\])");
        for(auto file:response["files"]) {
            auto url=file.is_string()?file.get<std::string>():text(file,"url");
            if(url.empty()) continue;
            const auto fragment=url.find('#');
            auto name=decode(fragment==std::string::npos?url.substr(url.find_last_of('/')+1):url.substr(fragment+1));
            std::smatch m;std::string id;
            if(std::regex_search(name,m,idpattern)) id=upper(m[1]);
            json version=nullptr;std::string kind="UNKNOWN",base_id=id;
            if(std::regex_search(name,m,std::regex(R"(\[v([0-9]+)\])",std::regex::icase))) {
                try {version=std::stoull(m[1]);}catch(...){}
            }
            if(!id.empty()) {
                auto number=std::stoull(id,nullptr,16);kind=(number&0xfff)==0x800?"UPDATE":(number&0x1fff)?"DLC":"BASE";
                std::ostringstream formatted;formatted<<std::uppercase<<std::hex<<std::setw(16)<<std::setfill('0')<<(number&~uint64_t(0x1fff));base_id=formatted.str();
            }
            auto clean=std::regex_replace(name,std::regex(R"(\s*\[[^\]]*\])"),"");
            clean=std::regex_replace(clean,std::regex(R"(\.(nsp|nsz|xci)$)",std::regex::icase),"");
            while(!clean.empty()&&std::isspace(static_cast<unsigned char>(clean.back()))) clean.pop_back();
            result["items"].push_back({{"name",clean.empty()?name:clean},{"filename",name},{"titleId",base_id},{"appId",id},{"kind",kind},
                {"version",version},{"sourceUrl",resolve_url(base,url)},{"size",file.is_object()?file.value("size",json(nullptr)):json(nullptr)},
                {"identitySource","filename hint; package validation pending"}});
        }
    }
    return result;
}
// Splits the downloadable URLs out of a fetched catalogue and remembers the title
// names so installed files without metadata still show a real name. Runs once per
// network fetch, never on a cached serve.
static json index_catalogue(const json& store,json& result) {
    {std::lock_guard<std::mutex> guard(library_lock);
        bool changed=false;
        for(const auto& item:result["items"]) if(!text(item,"titleId").empty()&&item["kind"]=="BASE") {
            auto& slot=known_titles[text(item,"titleId")];
            if(slot!=text(item,"name")) {slot=text(item,"name");changed=true;}
        }
        if(changed) {const auto path=data_dir+"/library-titles.json";std::ofstream f(path+".tmp");f<<known_titles.dump();f.close();if(f) rename((path+".tmp").c_str(),path.c_str());}
    }
    json sources=json::object();
    for(auto& item:result["items"]) {
        auto source=text(item,"sourceUrl");item.erase("sourceUrl");
        if(!source.empty()) {auto id=entry_id(source);item["entryId"]=id;sources[id]={{"url",source},{"name",item["name"]},{"size",item["size"]},{"titleId",text(item,"titleId")}};}
    }
    {std::lock_guard<std::mutex> guard(sources_lock);download_sources[text(store,"id")]=sources;}
    return sources;
}
// Applies the title metadata that is available right now. Called on every serve, so
// a cached catalogue starts showing titles as soon as the titledb dump lands.
static void enrich_catalogue(json& result) {
    const auto snapshot=metadata_snapshot();
    if(!snapshot) return;
    for(auto& item:result["items"]) {
        const auto id=text(item,"titleId");if(id.empty()) continue;
        auto found=snapshot->find(id);
        if(found==snapshot->end()) continue;
        const auto& record=*found;
        item["metadata"]=record;
        item["metadata"]["sourceIconUrl"]=text(record,"iconUrl");
        item["metadata"]["iconUrl"]="/api/artwork/"+id;
        auto name=text(record,"name");if(!name.empty()) item["name"]=name;
    }
}
// Catalogue caches. A store catalogue costs dozens of paginated round trips and
// changes slowly, so it is served from memory or disk first and refreshed in the
// background. Cached copies hold no metadata, so a metadata arrival enriches them
// without a refetch, and the installed-games page never waits for the dump.
struct CatalogueCacheEntry {
    std::shared_ptr<const json> value;
    std::shared_ptr<const json> sources;
    std::shared_ptr<const json> artwork;
    std::string source;
    std::chrono::steady_clock::time_point at;
};
static std::mutex catalogue_lock;
static std::map<std::string,CatalogueCacheEntry> catalogue_cache;
static std::map<std::string,json> catalogue_errors;
static std::set<std::string> catalogue_pending;
static std::condition_variable catalogue_cv;
static std::deque<std::pair<json,std::string>> catalogue_jobs;
static std::vector<std::thread> catalogue_workers;
static std::atomic<bool> catalogue_stop{false};
static constexpr auto CATALOGUE_TTL=std::chrono::seconds(300);
static std::string catalogue_path(const std::string& id) {return data_dir+"/catalogue-"+id+".json";}
static json catalogue_artwork(const std::string& id) {
    std::lock_guard<std::mutex> guard(artwork_lock);
    auto found=store_artwork.find(id);
    return found==store_artwork.end()?json::object():json(found->second);
}
static void persist_artwork_sources(const std::string& id,const json& artwork) {
    if(!artwork.is_object()) return;
    try {
        const auto path=data_dir+"/artwork-sources-"+id+".json";
        std::ofstream f(path+".tmp",std::ios::binary|std::ios::trunc);f<<artwork.dump();f.close();
        if(!f||rename((path+".tmp").c_str(),path.c_str())!=0) unlink((path+".tmp").c_str());
    } catch(...) {}
}
static void restore_catalogue_artwork(const std::string& id,const json& artwork) {
    if(!artwork.is_object()) return;
    std::lock_guard<std::mutex> guard(artwork_lock);
    auto& target=store_artwork[id];
    for(auto it=artwork.begin();it!=artwork.end();++it) if(it.value().is_string()) target[it.key()]=it.value().get<std::string>();
    artwork_source_cache_loaded.insert(id);
    persist_artwork_sources(id,artwork);
}
// A cached catalogue is only valid for the store definition that produced it, so
// editing a store's URL, type or username invalidates its cache instead of serving
// stale URLs that no longer download.
static std::string catalogue_source(const json& store) {
    return text(store,"url")+"|"+text(store,"type")+"|"+text(store,"username");
}
// A catalogue can be tens of megabytes, so only a few are kept in memory; the
// rest stay on disk and are re-read when the store is opened again. The cached
// documents are shared and immutable, so a request copies a pointer instead of
// deep-copying tens of megabytes while holding catalogue_lock.
static constexpr size_t CATALOGUE_MEMORY_LIMIT=3;
static void store_catalogue_cache(const std::string& id,const std::string& source,const json& value,const json& sources,const json& artwork) {
    {std::lock_guard<std::mutex> guard(catalogue_lock);
        catalogue_cache[id]={std::make_shared<const json>(value),std::make_shared<const json>(sources),
            std::make_shared<const json>(artwork),source,std::chrono::steady_clock::now()};
        while(catalogue_cache.size()>CATALOGUE_MEMORY_LIMIT) {
            auto oldest=catalogue_cache.begin();
            for(auto it=catalogue_cache.begin();it!=catalogue_cache.end();++it) if(it->second.at<oldest->second.at) oldest=it;
            if(oldest->first==id) break;
            catalogue_cache.erase(oldest);
        }}
    const auto path=catalogue_path(id);
    try {
        std::ofstream f(path+".tmp",std::ios::binary|std::ios::trunc);
        f<<json({{"version",1},{"savedAt",static_cast<long long>(time(nullptr))},{"source",source},
            {"catalogue",value},{"sources",sources},{"artwork",artwork}}).dump();
        f.close();
        if(!f||rename((path+".tmp").c_str(),path.c_str())!=0) unlink((path+".tmp").c_str());
    } catch(...) {}
    persist_artwork_sources(id,artwork);
}
static bool load_catalogue_cache(const std::string& id,const std::string& source,
        std::shared_ptr<const json>& value,std::shared_ptr<const json>& sources,std::shared_ptr<const json>& artwork) {
    {std::lock_guard<std::mutex> guard(catalogue_lock);
        auto found=catalogue_cache.find(id);
        if(found!=catalogue_cache.end()&&found->second.source==source) {
            value=found->second.value;sources=found->second.sources;artwork=found->second.artwork;return true;}}
    try {
        auto saved=read_json(catalogue_path(id));
        if(!saved.is_object()||!saved.contains("catalogue")||!saved["catalogue"].is_object()) return false;
        if(saved.value("source",std::string())!=source) return false;
        value=std::make_shared<const json>(std::move(saved["catalogue"]));
        sources=std::make_shared<const json>(saved.value("sources",json::object()));
        artwork=std::make_shared<const json>(saved.value("artwork",json::object()));
        {std::lock_guard<std::mutex> guard(catalogue_lock);
            catalogue_cache[id]={value,sources,artwork,source,std::chrono::steady_clock::now()};
            while(catalogue_cache.size()>CATALOGUE_MEMORY_LIMIT) {
                auto oldest=catalogue_cache.begin();
                for(auto it=catalogue_cache.begin();it!=catalogue_cache.end();++it) if(it->second.at<oldest->second.at) oldest=it;
                if(oldest->first==id) break;
                catalogue_cache.erase(oldest);
            }}
        return true;
    } catch(...) {return false;}
}
static bool catalogue_is_stale(const std::string& id) {
    std::lock_guard<std::mutex> guard(catalogue_lock);
    auto found=catalogue_cache.find(id);
    return found==catalogue_cache.end()||std::chrono::steady_clock::now()-found->second.at>=CATALOGUE_TTL;
}
static bool catalogue_refreshing(const std::string& id) {
    std::lock_guard<std::mutex> guard(catalogue_lock);return catalogue_pending.count(id)>0;
}
static json catalogue_error(const std::string& id) {
    std::lock_guard<std::mutex> guard(catalogue_lock);
    auto found=catalogue_errors.find(id);return found==catalogue_errors.end()?json(nullptr):found->second;
}
static void restore_catalogue_sources(const json& store,const json& sources) {
    if(!sources.is_object()) return;
    {std::lock_guard<std::mutex> guard(sources_lock);download_sources[text(store,"id")]=sources;}
}
static json catalogue_fetch(const json& store) {
    const auto id=text(store,"id");
    auto value=fetch_catalogue(store);
    auto sources=index_catalogue(store,value);
    store_catalogue_cache(id,catalogue_source(store),value,sources,catalogue_artwork(id));
    {std::lock_guard<std::mutex> guard(catalogue_lock);catalogue_errors.erase(id);}
    return value;
}
static bool catalogue_refresh_async(const json& store) {
    const auto id=text(store,"id");
    {std::lock_guard<std::mutex> guard(catalogue_lock);
        if(catalogue_pending.count(id)) return false;
        catalogue_pending.insert(id);catalogue_jobs.emplace_back(store,id);}
    catalogue_cv.notify_one();
    return true;
}
static void catalogue_worker_main() {
    while(true) {
        std::pair<json,std::string> job;
        {std::unique_lock<std::mutex> lock(catalogue_lock);
            catalogue_cv.wait(lock,[]{return catalogue_stop.load()||!catalogue_jobs.empty();});
            if(catalogue_stop) return;
            job=std::move(catalogue_jobs.front());catalogue_jobs.pop_front();}
        json error;
        try {catalogue_fetch(job.first);} catch(const std::exception& e) {error=e.what();}
        {std::lock_guard<std::mutex> lock(catalogue_lock);
            catalogue_pending.erase(job.second);
            if(!error.is_null()) catalogue_errors[job.second]=error;}
        catalogue_cv.notify_all();
    }
}
static void catalogue_start() {for(int i=0;i<2;i++) catalogue_workers.emplace_back(catalogue_worker_main);}
static void catalogue_shutdown() {
    {std::lock_guard<std::mutex> lock(catalogue_lock);catalogue_stop=true;}
    catalogue_cv.notify_all();
    for(auto& worker:catalogue_workers) if(worker.joinable()) worker.join();
    catalogue_workers.clear();
}
// Cached first, network second. `refresh` asks for a forced update but still
// answers from the cached copy at once, so the page never blanks out.
static json catalogue_serve(const json& store,const std::string& id,bool refresh) {
    std::shared_ptr<const json> value,sources,artwork;
    if(load_catalogue_cache(id,catalogue_source(store),value,sources,artwork)) {
        restore_catalogue_sources(store,*sources);
        restore_catalogue_artwork(id,*artwork);
        const bool stale=catalogue_is_stale(id);
        if(refresh||stale) catalogue_refresh_async(store);
        json result=*value;
        enrich_catalogue(result);
        result["cached"]=true;result["stale"]=stale;result["refreshing"]=catalogue_refreshing(id);
        return result;
    }
    // First ever load is also asynchronous. The browser gets an empty, valid
    // catalogue immediately and polls the same cache endpoint until the store
    // response lands; a slow or unavailable store must never block the UI.
    catalogue_refresh_async(store);
    json result={{"items",json::array()},{"type",store["type"]},{"name",store["name"]},
        {"cached",false},{"stale",false},{"refreshing",true}};
    const auto error=catalogue_error(id);
    if(!error.is_null()) result["refreshError"]=error;
    return result;
}

int main(int argc,char** argv) {
    std::thread initialization;
    try {
        set_payload_name();
        notify(std::string("PSFoil ")+VERSION+" starting");
        umask(0077);
        int port=argc>1?std::stoi(argv[1]):8466;
        if(port<1024||port>65535) throw std::runtime_error("Invalid listening port");
        httplib::Server server;
        server.set_socket_options([](auto socket){int reuse=1;setsockopt(socket,SOL_SOCKET,SO_REUSEADDR,&reuse,sizeof(reuse));});
        // Claim the port before moving/loading data belonging to an older payload.
        if(!server.bind_to_port("0.0.0.0",port)) throw std::runtime_error("Port already in use or cannot listen");
#ifdef PSFOIL_PS5
        data_dir="/data/psfoil";
        migrate_data("/data/fivefoil"); // Compatibility migration only.
#else
        data_dir=getenv("PSFOIL_DATA_DIR")?getenv("PSFOIL_DATA_DIR"):".psfoil-dev";
        if(!getenv("PSFOIL_DATA_DIR")) migrate_data(".fivefoil-dev");
#endif
        if(mkdir(data_dir.c_str(),0700)!=0 && errno!=EEXIST) throw std::runtime_error("Cannot create PSFoil data directory");
        settings={{"region","US"},{"language","en"},{"theme","red"},{"stores",json::array()}};
        load_settings();
        try {auto saved=read_json(data_dir+"/library-titles.json");if(saved.is_object()) known_titles=std::move(saved);} catch(...) {}
        if(!settings.contains("theme")) settings["theme"]="red";
        if(!settings.contains("appearance")) settings["appearance"]=text(settings,"theme")=="light"?"light":"dark";
        if(text(settings,"theme")=="light") settings["theme"]="red";
        const std::string suffix=":"+std::to_string(port);
        hosts={"localhost"+suffix,"127.0.0.1"+suffix,"[::1]"+suffix};
        ifaddrs* addresses=nullptr;
        if(getifaddrs(&addresses)==0) {
            for(auto* a=addresses;a;a=a->ifa_next) if(a->ifa_addr && a->ifa_addr->sa_family==AF_INET) {
                char ip[INET_ADDRSTRLEN]; auto* sa=reinterpret_cast<sockaddr_in*>(a->ifa_addr);
                if(inet_ntop(AF_INET,&sa->sin_addr,ip,sizeof(ip))) {hosts.insert(std::string(ip)+suffix);if(std::string(ip).rfind("127.",0)!=0) lan_urls.push_back("http://"+std::string(ip)+suffix);}
            }
            freeifaddrs(addresses);
        }
        // httplib parks one worker thread per *live connection*, not per request.
        // The console browser holds a page load, the settings poller and a dozen
        // artwork tiles open at once, so a 4-thread pool leaves every worker
        // asleep on an idle keep-alive socket: new requests (the catalogue
        // itself) then wait in the accept queue for a thread to time out.
        server.new_task_queue=[] {return new httplib::ThreadPool(32);};
        server.set_keep_alive_timeout(2);
        server.set_keep_alive_max_count(64);
        server.set_payload_max_length(UPLOAD_CHUNK_SIZE);server.set_read_timeout(10);server.set_write_timeout(15);
        server.set_default_headers({{"Cache-Control","no-store"},{"X-Content-Type-Options","nosniff"},
            {"Referrer-Policy","no-referrer"},{"Content-Security-Policy","default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' https:; object-src 'none'; frame-ancestors 'none'; base-uri 'none'"}});
        server.set_pre_routing_handler([](const auto& req,auto& res) {
            if(!(req.method=="PUT"&&req.path.rfind("/api/uploads/",0)==0)&&req.get_header_value("Content-Length").size()>0) {
                try {if(std::stoull(req.get_header_value("Content-Length"))>64*1024) {reply(res,{{"error","Request too large"}},413);return httplib::Server::HandlerResponse::Handled;}} catch(...) {reply(res,{{"error","Invalid request length"}},400);return httplib::Server::HandlerResponse::Handled;}
            }
            if(!trusted_request(req)) {reply(res,{{"error","Unrecognized host or browser origin"}},403);return httplib::Server::HandlerResponse::Handled;}
            return httplib::Server::HandlerResponse::Unhandled;
        });
        server.set_exception_handler([](const auto&,auto& res,std::exception_ptr e) {
            res.set_header("Connection","close");
            try {if(e) std::rethrow_exception(e);} catch(const json::exception&) {reply(res,{{"error","Invalid request or unexpected catalogue structure"}},400);}
            catch(const std::exception& ex) {reply(res,{{"error",ex.what()}},400);}
        });
        server.Get("/",[](const auto&,auto& r){
            const auto config=public_settings();auto theme=text(config,"theme","red"),appearance=text(config,"appearance","dark");
            if(theme!="red"&&theme!="green"&&theme!="blue"&&theme!="orange"&&theme!="pink"&&theme!="magenta"&&theme!="cyan"&&theme!="purple") theme="red";
            if(appearance!="light") appearance="dark";
            std::string html(reinterpret_cast<const char*>(index_html),index_html_size),bootstrap=config.dump();
            size_t pos=0;while((pos=bootstrap.find('<',pos))!=std::string::npos) {bootstrap.replace(pos,1,"\\u003c");pos+=6;}
            const auto tag=html.find("<html lang=\"en\">");if(tag!=std::string::npos) html.replace(tag,16,"<html lang=\"en\" data-theme=\""+theme+"\" data-appearance=\""+appearance+"\">");
            const auto head=html.find("</head>");html.insert(head,"<script id=\"bootstrapSettings\" type=\"application/json\">"+bootstrap+"</script>");
            r.set_header("Cache-Control","no-store");r.set_content(std::move(html),"text/html; charset=utf-8");
        });
        server.Get("/app.js",[](const auto&,auto& r){r.set_content(reinterpret_cast<const char*>(app_js),app_js_size,"application/javascript");});
        server.Get("/icons.js",[](const auto&,auto& r){r.set_content(reinterpret_cast<const char*>(icons_js),icons_js_size,"application/javascript");});
        server.Get(R"(/icons/([a-z]+))",[](const auto& req,auto& res){for(const auto& icon:ui_icons) {if(icon.name&&req.matches[1].str()==icon.name) {res.set_content(reinterpret_cast<const char*>(icon.data),icon.size,icon.mime);return;}}res.status=404;});
        server.Get("/boot.css",[](const auto&,auto& r){r.set_content(reinterpret_cast<const char*>(boot_css),boot_css_size,"text/css");});
        server.Get("/style.css",[](const auto&,auto& r){r.set_content(reinterpret_cast<const char*>(style_css),style_css_size,"text/css");});
        uploads_routes(server,paths);
        server.Get("/uploads.js",[](const auto&,auto& r){r.set_content(reinterpret_cast<const char*>(uploads_js),uploads_js_size,"application/javascript");});
        server.Get("/api/status",[](const auto&,auto& r){
            // This endpoint is polled every second while titledb loads. It must
            // remain memory-only: probing USB paths here can accumulate blocked
            // workers and starve the library poll.
            std::string tile;{std::lock_guard<std::mutex> guard(tile_lock);tile=tile_status;}
            reply(r,{{"version",VERSION},{"lanUrls",lan_urls},{"stage","download manager"},{"downloadsAvailable",true},{"settingsPath",data_dir+"/settings.json"},{"artworkCache",data_dir+"/artwork"},{"tile",tile},
                {"library",{{"scanMs",library_scan_ms.load()},{"waitMs",library_wait_ms.load()},{"files",library_scan_files.load()},
                    {"inspected",library_scan_inspected.load()},{"stale",library_stale.load()},{"scanning",library_scanning.load()}}},
                {"metadata",metadata_status()}});
        });
        server.Get("/api/library",[](const auto& req,auto& res){
            // The response is always the published scan: this request never waits
            // for the filesystem walk. `scanning` tells the page to poll until the
            // walk has finished, `metadataReady` until the titledb has landed.
            library_merge_completed_downloads();
            if(req.has_param("refresh")) library_request_scan();
            auto library=installed_games();
            // Warm the artwork for the games the page is about to show, so the
            // first image requests already hit the cache instead of retrying.
            std::set<std::string> warmed;
            for(const auto& item:library["items"]) {
                const auto id=text(item,"titleId");
                if(id.size()==16&&warmed.insert(id).second) artwork_enqueue(id);
            }
            library["metadata"]=metadata_status();
            reply(res,library);
        });
        server.Post("/api/library/delete",[](const auto& req,auto& res){reply(res,delete_installed(json::parse(req.body)));});
        server.Post("/api/library/convert",[](const auto& req,auto& res){reply(res,convert_installed(json::parse(req.body)),202);});
        server.Post("/api/preferences",[](const auto& req,auto& res){
            const auto value=json::parse(req.body);if(!value.contains("showInstalled")||!value["showInstalled"].is_boolean()) throw std::runtime_error("Invalid installed-games preference");
            std::lock_guard<std::mutex> guard(settings_lock);auto next=settings;next["showInstalled"]=value["showInstalled"];save_settings(next);settings=std::move(next);reply(res,{{"saved",true}});
        });
        server.Get(R"(/api/artwork/([0-9A-Fa-f]{16}))",[](const auto& req,auto& res){
            const auto id=upper(req.matches[1].str());if(cached_artwork(id,res)) return;
            // Answer at once and warm the cache in the background; the page retries.
            artwork_enqueue(id);res.set_header("Retry-After","2");res.status=404;
        });
        server.Post("/api/tile/install",[port](const auto&,auto& r){std::lock_guard<std::mutex> work(tile_work_lock);const auto result=install_tile(port,true);std::lock_guard<std::mutex> guard(tile_lock);tile_status=result;reply(r,{{"tile",tile_status}});});
        server.Post("/api/quit",[&server](const auto&,auto& res){quit_requested=true;uploads_shutdown();downloads_request_stop();reply(res,{{"stopping",true}});server.stop();});
        server.Get("/api/downloads",[](const auto&,auto& res){reply(res,{{"jobs",download_list()}});});
        server.Post("/api/downloads/clear",[](const auto& req,auto& res){reply(res,{{"cleared",download_clear(text(json::parse(req.body),"id"))}});});
        server.Post(R"(/api/downloads/([a-zA-Z0-9]+)/cancel)",[](const auto& req,auto& res){if(!download_cancel(req.matches[1])) reply(res,{{"error","Download not found"}},404);else reply(res,{{"cancelled",true}});});
        server.Post("/api/downloads",[](const auto& req,auto& res){
            const json value=json::parse(req.body);const auto store_id=text(value,"storeId");json store;
            const bool grouped=value.contains("entryIds");const json ids=grouped?value["entryIds"]:json::array({text(value,"entryId")});
            if(!ids.is_array()||ids.empty()||ids.size()>50) throw std::runtime_error("Choose between 1 and 50 files for a game download");
            std::vector<json> sources;
            {std::lock_guard<std::mutex> guard(sources_lock);auto s=download_sources.find(store_id);
                if(s==download_sources.end()) throw std::runtime_error("Refresh this store before downloading");
                for(const auto& id:ids) {if(!id.is_string()) throw std::runtime_error("Invalid download entry");auto item=s->second.find(id.get<std::string>());if(item==s->second.end()) throw std::runtime_error("Refresh this store before downloading");sources.push_back(item->second);}
            }
            {std::lock_guard<std::mutex> guard(settings_lock);for(const auto& s:settings["stores"]) if(text(s,"id")==store_id) store=s;}
            if(store.is_null()) throw std::runtime_error("Refresh this store before downloading");
            const auto locations=paths();if(locations.contains("error")) throw std::runtime_error("ProsperoEden configuration is unavailable");
            const auto game_id=upper(text(sources.front(),"titleId")),batch_id=grouped?random_hex(12):"";
            std::vector<DownloadSource> jobs;json result_ids=json::array();
            for(const auto& source:sources) {
                if(grouped&&upper(text(source,"titleId"))!=game_id) throw std::runtime_error("Choose files for one game at a time");
                DownloadSource job;job.id=random_hex(12);job.name=text(source,"name");job.url=text(source,"url");job.auth_origin=parse_url(text(store,"url")).origin;
                job.username=text(store,"username");job.password=text(store,"password");job.root=text(locations,"downloadRoot");job.work=text(locations,"work");job.keys=text(locations,"keys");job.split=locations.value("splitDownloads",true);job.batch_id=batch_id;job.game_id=grouped?game_id:"";
                if(source["size"].is_number_unsigned()) job.expected_size=source["size"].get<uint64_t>();
                else if(source["size"].is_number_integer()&&source["size"].get<int64_t>()>=0) job.expected_size=source["size"].get<uint64_t>();
                result_ids.push_back(job.id);jobs.push_back(std::move(job));
            }
            if(grouped) {
                const auto title=text(value,"title",text(sources.front(),"name"));if(title.empty()||title.size()>512) throw std::runtime_error("Invalid game title");
                std::string base_path;
                if(!game_id.empty()) {const auto library=installed_games();for(const auto& item:library["items"]) if(text(item,"titleId")==game_id&&item["kind"]=="BASE") {base_path=text(item,"path");break;}}
                download_enqueue_batch(jobs,title,base_path);reply(res,{{"batchId",batch_id},{"ids",result_ids}},202);
            } else {download_enqueue(jobs.front());reply(res,{{"id",jobs.front().id}},202);}
        });
        server.Get("/api/settings",[](const auto&,auto& r){reply(r,public_settings());});
        server.Get("/api/settings/raw",[](const auto&,auto& res){
            std::lock_guard<std::mutex> guard(settings_lock);const auto path=data_dir+"/settings.json";const bool exists=access(path.c_str(),F_OK)==0;
            auto value=exists?read_json(path):settings;
            if(value.contains("stores")&&value["stores"].is_array()) for(auto& store:value["stores"]) if(store.contains("password")) store["password"]="[redacted]";
            reply(res,{{"path",path},{"exists",exists},{"config",value}});
        });
        server.Post("/api/settings",[](const auto& req,auto& res) {
            auto value=json::parse(req.body);
            const auto region=text(value,"region"),language=text(value,"language");
            auto theme=text(value,"theme","red");
            const auto appearance=text(value,"appearance",theme=="light"?"light":"dark");if(theme=="light") theme="red";
            const auto directory=text(value,"downloadDirectory");
            if(!directory.empty()&&(directory.size()>900||directory[0]!='/'||directory=="/"||std::regex_search(directory,std::regex(R"((^|/)\.\.(/|$))"))||directory.find_first_of("\r\n")!=std::string::npos)) throw std::runtime_error("Choose an absolute custom download directory");
            if(value.contains("splitDownloads")&&!value["splitDownloads"].is_boolean()) throw std::runtime_error("Invalid subfolder option");
            if(theme!="red"&&theme!="green"&&theme!="blue"&&theme!="orange"&&theme!="magenta"&&theme!="pink"&&theme!="cyan"&&theme!="purple") throw std::runtime_error("Unknown accent colour");
            if(appearance!="light"&&appearance!="dark") throw std::runtime_error("Unknown appearance");
            if(!std::regex_match(region,std::regex("[A-Z]{2}"))||!std::regex_match(language,std::regex("[a-z]{2}"))) throw std::runtime_error("Use a two-letter region and language");
            if(!value.contains("stores")||!value["stores"].is_array()||value["stores"].size()>20) throw std::runtime_error("Settings support up to 20 stores");
            std::lock_guard<std::mutex> g(settings_lock);
            json next={{"region",region},{"language",language},{"theme",theme},{"appearance",appearance},{"downloadDirectory",directory},{"splitDownloads",value.value("splitDownloads",true)},{"showInstalled",settings.value("showInstalled",false)},{"stores",json::array()}};
            std::set<std::string> ids;
            for(auto store:value["stores"]) {
                auto id=text(store,"id"); if(id.empty()) id=random_hex(8);
                if(!std::regex_match(id,std::regex("[a-zA-Z0-9_-]{1,64}"))||!ids.insert(id).second) throw std::runtime_error("Invalid or duplicate store ID");
                auto type=text(store,"type");if(type!="ownfoil"&&type!="tinfoil") throw std::runtime_error("Select Ownfoil API or Tinfoil JSON");
                auto name=text(store,"name"),url=text(store,"url"),username=text(store,"username");
                if(name.empty()||name.size()>100||username.size()>256) throw std::runtime_error("Invalid store name or username");
                const auto start=url.find_first_not_of(" \t\r\n"),end=url.find_last_not_of(" \t\r\n");
                url=start==std::string::npos?"":url.substr(start,end-start+1);
                if(!url.empty()&&url.find("://")==std::string::npos) url="https://"+url;
                parse_url(url);
                std::string password=text(store,"password");
                if(!store.contains("password")) for(const auto& old:settings["stores"]) if(text(old,"id")==id) password=text(old,"password");
                if(password.size()>1024) throw std::runtime_error("Password too long");
                next["stores"].push_back({{"id",id},{"name",name},{"type",type},{"url",url},{"username",username},{"password",password}});
            }
            save_settings(next);
            bool changed=region!=text(settings,"region")||language!=text(settings,"language");
            settings=next;
            if(changed) clear_metadata();
            reply(res,{{"saved",true}});
        });
        server.Get(R"(/api/stores/([A-Za-z0-9_-]+)/catalogue)",[](const auto& req,auto& res) {
            const auto id=req.matches[1].str();
            json selected;
            {std::lock_guard<std::mutex> g(settings_lock);for(auto& store:settings["stores"]) if(text(store,"id")==id) selected=store;}
            if(selected.is_null()) {reply(res,{{"error","Store not found"}},404);return;}
            // ?peek=1 never touches the network: it reports the cached copy and
            // whether a background refresh is still running, so the page can poll
            // without re-triggering a fetch.
            if(req.has_param("peek")) {
                std::shared_ptr<const json> value,sources,artwork;
                if(!load_catalogue_cache(id,catalogue_source(selected),value,sources,artwork)) {reply(res,{{"cached",false},{"refreshing",catalogue_refreshing(id)}},200);return;}
                restore_catalogue_sources(selected,*sources);
                restore_catalogue_artwork(id,*artwork);
                json result=*value;
                enrich_catalogue(result);
                result["cached"]=true;result["refreshing"]=catalogue_refreshing(id);result["stale"]=catalogue_is_stale(id);
                const auto error=catalogue_error(id);
                if(!error.is_null()) result["refreshError"]=error;
                reply(res,result);
                return;
            }
            auto catalogue=catalogue_serve(selected,id,req.has_param("refresh"));
            catalogue["metadata"]=metadata_status();
            reply(res,catalogue);
        });
        server.Get(R"(/api/stores/([A-Za-z0-9_-]+)/artwork/([0-9A-Fa-f]{16}))",[](const auto& req,auto& res) {
            const auto title_id=upper(req.matches[2].str());if(cached_artwork(title_id,res)) return;
            // Answer at once and warm the cache in the background; the page retries.
            artwork_enqueue(title_id,req.matches[1].str());res.set_header("Retry-After","2");res.status=404;
        });
        server.Post("/api/metadata/refresh",[](const auto&,auto& res) {
            // The titledb download is ~86 MiB. Run it in the background so the
            // request thread stays free for the UI's progress polls.
            if(metadata_refresh_running.exchange(true)) {reply(res,metadata_status(),202);return;}
            if(metadata_refresh_thread.joinable()) metadata_refresh_thread.join();
            {std::lock_guard<std::mutex> guard(metadata_swap_lock);metadata_error.clear();}
            try {metadata_refresh_thread=std::thread(metadata_refresh_worker);}
            catch(...) {metadata_refresh_running=false;throw;}
            reply(res,metadata_status(),202);
        });
        downloads_start();artwork_start();catalogue_start();library_start();
        // Restore the last complete library response without touching the game
        // storage. A full reconciliation is only needed for a first run or an
        // explicit refresh; unchanged installed games must open immediately.
        if(!library_restore_cache()) library_request_scan();
        tile_status="initializing";
        // The tile install talks to a system service and can block for a long
        // time. The titledb load runs on its own thread so a slow or hanging
        // service call cannot delay the title database.
        metadata_startup_thread=std::thread([]{
            // Prefer the compact name/artwork index. Fall back to streaming the
            // raw titledb once and create the compact index for future launches.
            // Both paths stay off request threads.
            std::lock_guard<std::mutex> serial(metadata_refresh_lock);
            metadata_loading=true;
            const auto config=public_settings();const auto region=text(config,"region"),language=text(config,"language");
            try {
                auto lite=read_json(metadata_lite_path(region,language));
                if(!lite.is_object()||lite.empty()) throw std::runtime_error("Invalid compact titledb metadata");
                install_metadata(std::make_shared<const MetadataIndex>(std::move(lite)),region,language);
            } catch(...) {
                try {
                    std::ifstream input(data_dir+"/titledb."+region+"."+language+".json");
                    TitleDbReader parser;metadata_parse_count.store(0);
                    if(input && json::sax_parse(input,&parser)&&!parser.index.empty()) {
                        metadata_parse_count.store(parser.index.size());
                        save_metadata_lite(parser.index,region,language);
                        install_metadata(std::make_shared<const MetadataIndex>(std::move(parser.index)),region,language);
                    }
                } catch(...) {
                }
            }
            metadata_loading=false;
        });
        initialization=std::thread([port]{
            if(!quit_requested) {std::lock_guard<std::mutex> work(tile_work_lock);const auto result=install_tile(port);std::lock_guard<std::mutex> guard(tile_lock);tile_status=result;}
        });
        notify("PSFoil ready on port "+std::to_string(port));
        server.listen_after_bind();
        quit_requested=true;if(initialization.joinable()) initialization.join();
        uploads_shutdown();downloads_shutdown();artwork_shutdown();catalogue_shutdown();library_shutdown();
        if(metadata_startup_thread.joinable()) metadata_startup_thread.join();
        if(metadata_refresh_thread.joinable()) metadata_refresh_thread.join();
    } catch(const std::exception& e) {uploads_shutdown();quit_requested=true;if(initialization.joinable()) initialization.join();downloads_shutdown();artwork_shutdown();catalogue_shutdown();library_shutdown();if(metadata_startup_thread.joinable()) metadata_startup_thread.join();if(metadata_refresh_thread.joinable()) metadata_refresh_thread.join();notify(std::string("PSFoil: ")+e.what());return 1;}
    return 0;
}
