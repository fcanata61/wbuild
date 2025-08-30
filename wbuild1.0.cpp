/*
 * wbuild — ferramenta de build baseada em sources (Linux)
 * Linguagem: C++17 (single-file)
 * Compilação: g++ -std=c++17 -O2 -pthread -o wbuild wbuild.cpp
 * Dependências externas (em runtime, chamadas via shell):
 *   curl, git, tar, unzip (ou 7z), xz, gzip, bzip2, zstd, patch,
 *   fakeroot, strip, ldd, file, find, sha256sum, awk, sed
 *
 * Conceitos:
 *  - Variáveis expansíveis: ${VAR} vindas de env + arquivo recipe (.wbuild)
 *  - Diretórios padrão (expansíveis):
 *      ${WBUILD_HOME} (default ~/.cache/wbuild)
 *      ${SRC_DIR}     (default ${WBUILD_HOME}/sources)
 *      ${WORK_DIR}    (default ${WBUILD_HOME}/work)
 *      ${PKG_DIR}     (default ${WBUILD_HOME}/packages)
 *      ${BIN_DIR}     (default ${WBUILD_HOME}/bin)
 *      ${LOG_DIR}     (default ${WBUILD_HOME}/logs)
 *      ${REGISTRY}    (default ${WBUILD_HOME}/registry.db)
 *  - Subcomandos (com abreviações):
 *      help (h) — ajuda
 *      fetch (f, dl, get) — baixa (curl/git) e descompacta no WORK_DIR
 *      patch (p) — aplica patches (https://, git, ou diretório local)
 *      build (b) — executa hooks: preconfig -> build (com verificação sha256 automática)
 *      install (i) — hooks: preinstall -> postinstall; suporte DESTDIR; strip opcional; registra
 *      install-bin (ib) — instala binários pré-compilados (tar/zip) direto no BIN_DIR
 *      revdep (rdep) — verificador simples de dependências (ldd)
 *      clean (c) — limpa diretório de trabalho (WORK_DIR)
 *      strip (s) — aplica strip em BIN_DIR ou caminho informado
 *      log (lg) — mostra caminho de log de um step
 *      remove (rm) — remove staging DESTDIR e executa [postremove], remove do registro
 *
 *  - Recipe (.wbuild): formato ini-like, com variáveis e hooks:
 *     # Exemplo: mypkg.wbuild
 *     name=mypkg
 *     version=1.2.3
 *     source=https://example.org/mypkg-1.2.3.tar.gz
 *     patches=https://example.org/fix1.patch, ./patches, git+https://github.com/user/repo.git#branch
 *     sha256=<hash esperado do tarball>   # opcional (verificação adicional)
 *     destdir=${WORK_DIR}/dest
 *     builddir=${WORK_DIR}/build/mypkg-${version}
 *     strip=true
 *     [preconfig]
 *     ./configure --prefix=/usr
 *     [build]
 *     make -j$(nproc)
 *     [preinstall]
 *     fakeroot make DESTDIR=${destdir} install
 *     [postinstall]
 *     echo "Instalado em ${destdir}"
 *     [postremove]
 *     echo "Removido ${name}"
 *
 *  - Registro: registry.db (linhas “name|version|timestamp|sha256”)
 *  - Logs: ${LOG_DIR}/<name>-<step>.log
 *  - Verificação de integridade:
 *      - Em fetch de arquivo (curl), gera sha256 e grava em ${WORK_DIR}/sha256sums.txt (“HASH  FILE”)
 *      - Antes do build, verifica sha256 de todos os arquivos listados
 *      - Se recipe tiver “sha256=...”, também confere contra o artifact principal baixado
 *
 * Aviso: receitas executam comandos via shell (risco). Use em ambiente controlado.
 */

#include <bits/stdc++.h>
#include <filesystem>
#include <regex>
#include <thread>
#include <atomic>
#include <csignal>

namespace fs = std::filesystem;

// ===== Util: ANSI cores =====
namespace ansi {
    constexpr const char* reset   = "\033[0m";
    constexpr const char* bold    = "\033[1m";
    constexpr const char* dim     = "\033[2m";
    constexpr const char* red     = "\033[31m";
    constexpr const char* green   = "\033[32m";
    constexpr const char* yellow  = "\033[33m";
    constexpr const char* blue    = "\033[34m";
    constexpr const char* magenta = "\033[35m";
    constexpr const char* cyan    = "\033[36m";
    constexpr const char* gray    = "\033[90m";
}

// ===== Util: Spinner =====
class Spinner {
    std::atomic<bool> running{false};
    std::thread th;
    std::string msg;
public:
    void start(const std::string& m){
        msg=m; running=true;
        th=std::thread([this]{
            const char frames[] = {'|','/','-','\\'};
            size_t i=0;
            while(running.load()){
                std::fprintf(stderr, "\r%s%c %s%s", ansi::cyan, frames[i%4], msg.c_str(), ansi::reset);
                std::fflush(stderr);
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
                ++i;
            }
            std::fprintf(stderr, "\r%80s\r", "");
        });
    }
    void stop(){ running=false; if(th.joinable()) th.join(); }
    ~Spinner(){ stop(); }
};

// ===== Util: Exec comando com logging (anexa ao log) =====
struct ExecResult { int code; std::string stdout_s; std::string stderr_s; };

ExecResult exec_cmd(const std::string& cmd, const fs::path& logFile){
    fs::create_directories(logFile.parent_path());
    std::string full = cmd + " 1>>" + logFile.string() + " 2>&1";
    int code = std::system(full.c_str());
    return {code, "", ""};
}

// ===== Arquivo: leitura/escrita =====
std::string read_file(const fs::path& p){ std::ifstream f(p); std::ostringstream ss; ss<<f.rdbuf(); return ss.str(); }
void write_file(const fs::path& p, const std::string& s){ fs::create_directories(p.parent_path()); std::ofstream f(p); f<<s; }
void append_file(const fs::path& p, const std::string& s){ fs::create_directories(p.parent_path()); std::ofstream f(p, std::ios::app); f<<s; }

// ===== Variáveis expansíveis =====
std::string expand_vars(const std::string& in, const std::unordered_map<std::string,std::string>& vars){
    std::string out = in;
    std::regex re(R"(\$\{([A-Za-z0-9_\.\-]+)\})");
    std::smatch m;
    std::string res; res.reserve(out.size()*1.2);
    auto begin = out.cbegin();
    while(std::regex_search(begin, out.cend(), m, re)){
        res.append(m.prefix().first, m.prefix().second);
        auto key = m[1].str();
        auto it = vars.find(key);
        if(it!=vars.end()) res += it->second;
        else {
            const char* env = std::getenv(key.c_str());
            if(env) res += env; else res += m[0].str();
        }
        begin = m.suffix().first;
    }
    res.append(begin, out.cend());
    return res;
}

// ===== Recipe INI-like =====
struct Recipe {
    std::unordered_map<std::string,std::string> kv;
    std::vector<std::string> preconfig, build, preinstall, postinstall, postremove;
    std::string name() const { auto it=kv.find("name"); return it==kv.end()?"pkg":it->second; }
    std::string version() const { auto it=kv.find("version"); return it==kv.end()?"0":it->second; }
};

Recipe parse_recipe(const fs::path& file){
    Recipe r; std::ifstream f(file); std::string line; std::string section;
    if(!f) throw std::runtime_error("Não foi possível abrir recipe " + file.string());
    while(std::getline(f,line)){
        while(!line.empty() && (line.back()=='\r' || line.back()=='\n')) line.pop_back();
        std::string s=line;
        auto trim=[&](std::string &x){ size_t a=x.find_first_not_of(" \t"); size_t b=x.find_last_not_of(" \t"); if(a==std::string::npos) x.clear(); else x = x.substr(a,b-a+1); };
        trim(s);
        if(s.empty()||s.rfind("#",0)==0||s.rfind(";",0)==0) continue;
        if(s.front()=='[' && s.back()==']'){ section=s.substr(1,s.size()-2); continue; }
        auto eq = s.find('=');
        if(eq!=std::string::npos && section.empty()){
            std::string k=s.substr(0,eq), v=s.substr(eq+1); trim(k); trim(v); r.kv[k]=v; continue;
        }
        if(!section.empty()){
            if(section=="preconfig") r.preconfig.push_back(s);
            else if(section=="build") r.build.push_back(s);
            else if(section=="preinstall") r.preinstall.push_back(s);
            else if(section=="postinstall"||section=="posinstall") r.postinstall.push_back(s);
            else if(section=="postremove") r.postremove.push_back(s);
        }
    }
    return r;
}

// ===== Paths/Diretórios =====
struct Paths { fs::path HOME, SRC, WORK, PKG, BIN, LOG, REG; };

Paths make_paths(const std::unordered_map<std::string,std::string>& vars){
    auto get=[&](const std::string& k, const std::string& def){
        auto it=vars.find(k); if(it!=vars.end()) return fs::path(it->second);
        const char* e=getenv(k.c_str()); if(e) return fs::path(e);
        return fs::path(def);
    };
    fs::path WBUILD_HOME = get("WBUILD_HOME", (fs::path(getenv("HOME")?getenv("HOME"):"/")/".cache"/"wbuild").string());
    Paths p;
    p.HOME=WBUILD_HOME;
    p.SRC = get("SRC_DIR", (WBUILD_HOME/"sources").string());
    p.WORK= get("WORK_DIR",(WBUILD_HOME/"work").string());
    p.PKG = get("PKG_DIR", (WBUILD_HOME/"packages").string());
    p.BIN = get("BIN_DIR", (WBUILD_HOME/"bin").string());
    p.LOG = get("LOG_DIR", (WBUILD_HOME/"logs").string());
    p.REG = get("REGISTRY", (WBUILD_HOME/"registry.db").string());
    return p;
}
void ensure_dirs(const Paths& p){
    fs::create_directories(p.SRC); fs::create_directories(p.WORK); fs::create_directories(p.PKG);
    fs::create_directories(p.BIN); fs::create_directories(p.LOG); fs::create_directories(p.HOME);
    fs::create_directories(p.REG.parent_path());
}

// ===== Registro simples: name|version|timestamp|sha256 =====
struct RegItem { std::string name; std::string version; std::string time; std::string sha256; };

std::vector<RegItem> load_registry(const fs::path& reg){
    std::vector<RegItem> v; if(!fs::exists(reg)) return v;
    auto s=read_file(reg);
    std::istringstream ss(s); std::string line;
    while(std::getline(ss,line)){
        if(line.empty()) continue;
        size_t a=line.find('|'); if(a==std::string::npos) continue;
        size_t b=line.find('|',a+1); if(b==std::string::npos) continue;
        size_t c=line.find('|',b+1); if(c==std::string::npos) continue;
        RegItem it{ line.substr(0,a), line.substr(a+1,b-a-1), line.substr(b+1,c-b-1), line.substr(c+1) };
        v.push_back(std::move(it));
    }
    return v;
}
void save_registry(const fs::path& reg, const std::vector<RegItem>& v){
    std::ostringstream ss;
    for(auto &x:v) ss<<x.name<<"|"<<x.version<<"|"<<x.time<<"|"<<x.sha256<<"\n";
    write_file(reg, ss.str());
}
void registry_add(const fs::path& reg, const RegItem& item){ auto v=load_registry(reg); v.push_back(item); save_registry(reg,v); }
void registry_remove(const fs::path& reg, const std::string& name){
    auto v=load_registry(reg);
    v.erase(std::remove_if(v.begin(), v.end(), [&](auto &x){ return x.name==name; }), v.end());
    save_registry(reg,v);
}

std::string now_iso(){ std::time_t t=std::time(nullptr); char buf[64]; std::strftime(buf,sizeof(buf),"%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t)); return buf; }

// ===== SHA256 helpers =====
std::string compute_sha256(const fs::path& file){
    std::string cmd = "sha256sum '" + file.string() + "' | awk '{print $1}'";
    FILE* pipe = popen(cmd.c_str(),"r"); if(!pipe) return "";
    char buf[256]; std::string hash; if(fgets(buf,sizeof(buf),pipe)) hash=buf; pclose(pipe);
    hash.erase(std::remove(hash.begin(),hash.end(),'\n'),hash.end());
    hash.erase(std::remove(hash.begin(),hash.end(),'\r'),hash.end());
    return hash;
}

// Grava/atualiza linha "HASH  FILE" em ${WORK_DIR}/sha256sums.txt
void record_sha256(const fs::path& sumsFile, const fs::path& file, const std::string& hash){
    // Remove linhas do mesmo arquivo e acrescenta uma nova
    std::vector<std::string> lines;
    if(fs::exists(sumsFile)){
        std::istringstream ss(read_file(sumsFile)); std::string ln;
        while(std::getline(ss,ln)){
            if(ln.find("  "+file.string())==std::string::npos) lines.push_back(ln);
        }
    }
    lines.push_back(hash + "  " + file.string());
    std::ostringstream out; for(auto& l:lines) out<<l<<"\n";
    write_file(sumsFile, out.str());
}

int verify_sha256_pair(const fs::path& file, const std::string& expected){
    if(expected.empty()) return 0;
    auto got = compute_sha256(file);
    if(got.empty() || got!=expected){
        std::fprintf(stderr, "%s✖ sha256 mismatch: esperado=%s obtido=%s (%s)%s\n",
                     ansi::red, expected.c_str(), got.c_str(), file.c_str(), ansi::reset);
        return 1;
    }
    std::fprintf(stderr, "%s✔ sha256 verificado (%s)%s\n", ansi::green, file.c_str(), ansi::reset);
    return 0;
}

// Verifica todos os arquivos presentes em ${WORK_DIR}/sha256sums.txt
int verify_all_sha256(const fs::path& sumsFile){
    if(!fs::exists(sumsFile)) return 0; // nada a verificar
    std::istringstream ss(read_file(sumsFile)); std::string ln; int bad=0;
    while(std::getline(ss,ln)){
        if(ln.empty()) continue;
        // formato: HASH␠␠FILE
        size_t sep = ln.find("  ");
        if(sep==std::string::npos) continue;
        std::string hash = ln.substr(0,sep);
        fs::path file = ln.substr(sep+2);
        if(!fs::exists(file)){ std::fprintf(stderr,"%s✖ arquivo ausente p/ sha256: %s%s\n", ansi::red, file.c_str(), ansi::reset); bad++; continue; }
        auto got = compute_sha256(file);
        if(got!=hash){ std::fprintf(stderr,"%s✖ sha256 divergente: %s%s\n", ansi::red, file.c_str(), ansi::reset); bad++; }
    }
    if(bad==0) std::fprintf(stderr,"%s✔ sha256: todos ok%s\n", ansi::green, ansi::reset);
    return bad?1:0;
}

// ===== Rodar lista de comandos de uma seção =====
int run_section(const std::vector<std::string>& cmds,
                const std::unordered_map<std::string,std::string>& vars,
                const fs::path& logPath,
                const std::string& step)
{
    if(cmds.empty()) return 0;
    fs::create_directories(logPath.parent_path());
    int rc=0; size_t i=0;
    for(const auto& raw:cmds){
        std::string cmd = expand_vars(raw, vars);
        Spinner sp; sp.start("Executando ("+step+") "+std::to_string(++i)+"/"+std::to_string(cmds.size()));
        append_file(logPath, "# " + cmd + "\n");
        rc = exec_cmd(cmd, logPath).code;
        sp.stop();
        if(rc!=0){
            std::fprintf(stderr, "%s✖ Falha em '%s' (rc=%d). Ver log: %s%s\n", ansi::red, cmd.c_str(), rc, logPath.c_str(), ansi::reset);
            return rc;
        }
    }
    std::fprintf(stderr, "%s✔ %s concluído. Log: %s%s\n", ansi::green, step.c_str(), logPath.c_str(), ansi::reset);
    return 0;
}

// ===== Download (curl/git) e descompactação + sha256 =====
struct FetchInfo {
    int code{0};
    std::vector<fs::path> downloaded_files; // artefatos baixados (arquivos)
    std::vector<fs::path> unpack_roots;     // diretórios criados na extração
    std::string note;                       // mensagens auxiliares
};

bool ends_with(const std::string& s, const std::string& suf){
    return s.size()>=suf.size() && s.compare(s.size()-suf.size(), suf.size(), suf)==0;
}

// Detecta o diretório raiz criado após descompactar
static fs::path detect_top_dir(const fs::path& beforeDir, const fs::path& afterDir){
    // Se antes havia N entradas e depois há N+1, a nova pode ser a raiz
    (void)beforeDir;
    // Estratégia simples: buscar o diretório mais recente em afterDir
    fs::path best;
    std::time_t best_t = 0;
    for(auto& e : fs::directory_iterator(afterDir)){
        if(e.is_directory()){
            auto t = fs::last_write_time(e).time_since_epoch().count();
            if(t>best_t){ best_t=t; best=e.path(); }
        }
    }
    return best.empty()?afterDir:best;
}

int fetch_source_one(const std::string& urlRaw,
                     const fs::path& srcDir,
                     const fs::path& workDir,
                     const fs::path& logDir,
                     const fs::path& sumsFile,
                     FetchInfo& outInfo)
{
    fs::create_directories(srcDir);
    fs::create_directories(workDir);
    fs::path log = logDir/"fetch.log";

    std::string url = urlRaw;
    bool isGit = false;
    if(url.rfind("git+",0)==0){ url = url.substr(4); isGit=true; }
    if(url.rfind("git://",0)==0 || url.rfind("ssh://",0)==0) isGit=true;
    if(url.rfind("https://",0)==0 && url.find(".git")!=std::string::npos) isGit=true;

    if(isGit){
        // git clone (ou pull) e copiar p/ work
        std::string repoName = fs::path(url).stem().string();
        if(repoName==".git") repoName = fs::path(url).parent_path().stem().string();
        fs::path dest = srcDir/repoName;
        std::string cmd;
        if(fs::exists(dest/(".git"))) cmd = "git -C '"+dest.string()+"' pull --ff-only";
        else cmd = "git clone --depth=1 '"+url+"' '"+dest.string()+"'";
        int rc=exec_cmd(cmd, log).code; if(rc!=0) return rc;
        fs::path w = workDir/repoName; if(fs::exists(w)) fs::remove_all(w);
        std::string cpcmd = "cp -a '"+dest.string()+"' '"+w.string()+"'";
        rc=std::system(cpcmd.c_str()); if(rc!=0) return rc;
        outInfo.unpack_roots.push_back(w);
        outInfo.note += "git: "+url+"\n";
        return 0;
    }

    // arquivo via curl
    fs::path dest = srcDir / fs::path(url).filename();
    std::string curlcmd = "curl -L --fail -o '"+dest.string()+"' '"+url+"'";
    int rc = exec_cmd(curlcmd, log).code; if(rc!=0) return rc;

    // sha256 do artifact baixado
    auto hash = compute_sha256(dest);
    if(!hash.empty()){
        record_sha256(sumsFile, dest, hash);
        outInfo.downloaded_files.push_back(dest);
    }

    // descompactar para work
    auto beforeRootListing = workDir; // não precisamos listar; heurística pós-extract
    fs::create_directories(workDir);
    std::string f = dest.string();
    std::string unpack;
    if(ends_with(f,".tar.gz") || ends_with(f,".tgz")) unpack = "tar -xzf '"+f+"' -C '"+workDir.string()+"'";
    else if(ends_with(f,".tar.bz2")|| ends_with(f,".tbz2")) unpack = "tar -xjf '"+f+"' -C '"+workDir.string()+"'";
    else if(ends_with(f,".tar.xz")) unpack = "tar -xJf '"+f+"' -C '"+workDir.string()+"'";
    else if(ends_with(f,".tar.zst")) unpack = "tar --zstd -xf '"+f+"' -C '"+workDir.string()+"'";
    else if(ends_with(f,".zip")) unpack = "unzip -q '"+f+"' -d '"+workDir.string()+"'";
    else if(ends_with(f,".gz")) unpack = "mkdir -p '"+workDir.string()+"' && gunzip -c '"+f+"' > '"+(workDir/(dest.stem())).string()+"'";
    else if(ends_with(f,".xz")) unpack = "mkdir -p '"+workDir.string()+"' && xz -dc '"+f+"' > '"+(workDir/(dest.stem())).string()+"'";
    else if(ends_with(f,".bz2")) unpack = "mkdir -p '"+workDir.string()+"' && bzip2 -dc '"+f+"' > '"+(workDir/(dest.stem())).string()+"'";
    else unpack = "cp -a '"+f+"' '"+workDir.string()+"/'";

    rc = exec_cmd(unpack, log).code; if(rc!=0) return rc;

    auto top = detect_top_dir(beforeRootListing, workDir);
    if(!top.empty()) outInfo.unpack_roots.push_back(top);
    return 0;
}

// Orquestra fetch para “source=” (pode aceitar múltiplas fontes se usuário passar separado por espaços via vars)
int fetch_source(const std::string& sources,
                 const fs::path& srcDir,
                 const fs::path& workDir,
                 const fs::path& logDir,
                 const fs::path& sumsFile,
                 FetchInfo& infoOut)
{
    std::stringstream ss(sources);
    std::string item; int rc=0;
    while(ss>>item){
        FetchInfo tmp;
        rc = fetch_source_one(item, srcDir, workDir, logDir, sumsFile, tmp);
        if(rc!=0) return rc;
        // agrupa
        infoOut.downloaded_files.insert(infoOut.downloaded_files.end(), tmp.downloaded_files.begin(), tmp.downloaded_files.end());
        infoOut.unpack_roots.insert(infoOut.unpack_roots.end(), tmp.unpack_roots.begin(), tmp.unpack_roots.end());
        if(!tmp.note.empty()) infoOut.note += tmp.note;
    }
    return 0;
}

// ===== Aplicar patches =====
int apply_patches(const std::string& patches, const fs::path& cwd, const fs::path& logDir){
    if(patches.empty()) return 0;
    fs::path log = logDir/"patch.log";
    std::stringstream ss(patches); std::string item; int rc=0;
    auto trim=[](std::string &x){ size_t a=x.find_first_not_of(" \t"); size_t b=x.find_last_not_of(" \t"); if(a==std::string::npos) x.clear(); else x = x.substr(a,b-a+1); };

    while(std::getline(ss,item,',')){
        trim(item); if(item.empty()) continue;
        if(item.rfind("git+",0)==0){ // repo de patches
            std::string url=item.substr(4);
            fs::path tmp = cwd/".wbuild-patches"; if(fs::exists(tmp)) fs::remove_all(tmp);
            std::string cmd = "git clone --depth=1 '"+url+"' '"+tmp.string()+"'";
            rc=exec_cmd(cmd, log).code; if(rc!=0) return rc;
            for(auto &p: fs::recursive_directory_iterator(tmp)){
                if(p.is_regular_file() && p.path().extension()==".patch"){
                    std::string pcmd = "patch -p1 --forward < '"+p.path().string()+"'";
                    rc=exec_cmd("bash -lc 'cd \""+cwd.string()+"\" && "+pcmd+"'", log).code; if(rc!=0) return rc;
                }
            }
        } else if(item.rfind("http://",0)==0 || item.rfind("https://",0)==0){
            fs::path tmp = cwd/".wbuild-remote.patch";
            std::string cmd = "curl -L --fail -o '"+tmp.string()+"' '"+item+"'";
            rc=exec_cmd(cmd, log).code; if(rc!=0) return rc;
            rc=exec_cmd("bash -lc 'cd \""+cwd.string()+"\" && patch -p1 --forward < \""+tmp.string()+"\"'", log).code; if(rc!=0) return rc;
        } else {
            fs::path dir = fs::absolute(item);
            if(fs::is_directory(dir)){
                for(auto &p: fs::directory_iterator(dir)){
                    if(p.is_regular_file() && p.path().extension()==".patch"){
                        std::string pcmd = "patch -p1 --forward < '"+p.path().string()+"'";
                        rc=exec_cmd("bash -lc 'cd \""+cwd.string()+"\" && "+pcmd+"'", log).code; if(rc!=0) return rc;
                    }
                }
            } else if(fs::is_regular_file(dir)){
                rc=exec_cmd("bash -lc 'cd \""+cwd.string()+"\" && patch -p1 --forward < \""+dir.string()+"\"'", log).code; if(rc!=0) return rc;
            }
        }
    }
    std::fprintf(stderr, "%s✔ patches aplicados.%s\n", ansi::green, ansi::reset);
    return 0;
}
// ===== revdep (ldd) =====
int run_revdep(const fs::path& targetPath, const fs::path& logDir){
    fs::path log = logDir/"revdep.log";
    std::string cmd;
    if(fs::is_directory(targetPath)){
        cmd = "bash -lc 'set -e; "
              "find \""+targetPath.string()+"\" -type f -perm -111 -print0 | "
              "xargs -0 -I{} sh -c \"file -b '{}' | grep -q ELF && echo --- {} && ldd '{}' || true\"'";
    } else {
        cmd = "bash -lc 'file -b \""+targetPath.string()+"\" | grep -q ELF && ldd \""+targetPath.string()+"\" || echo \"(não é ELF)\"'";
    }
    int rc = exec_cmd(cmd, log).code;
    if(rc==0) std::fprintf(stderr, "%s✔ revdep concluído. Log: %s%s\n", ansi::green, log.c_str(), ansi::reset);
    else std::fprintf(stderr, "%s✖ revdep falhou. Ver log: %s%s\n", ansi::red, log.c_str(), ansi::reset);
    return rc;
}

// ===== strip =====
int run_strip(const fs::path& targetPath, const fs::path& logDir){
    fs::path log = logDir/"strip.log";
    std::string cmd;
    if(fs::is_directory(targetPath)){
        cmd = "bash -lc 'set -e; "
              "find \""+targetPath.string()+"\" -type f -perm -111 -print0 | "
              "xargs -0 -I{} sh -c \"file -b '{}' | grep -q ELF && strip -s '{}' 2>/dev/null || true\"'";
    } else {
        cmd = "bash -lc 'file -b \""+targetPath.string()+"\" | grep -q ELF && strip -s \""+targetPath.string()+"\" || true'";
    }
    int rc = exec_cmd(cmd, log).code;
    if(rc==0) std::fprintf(stderr, "%s✔ strip concluído. Log: %s%s\n", ansi::green, log.c_str(), ansi::reset);
    else std::fprintf(stderr, "%s✖ strip falhou. Ver log: %s%s\n", ansi::red, log.c_str(), ansi::reset);
    return rc;
}

// ===== limpar WORK_DIR =====
int run_clean(const fs::path& workDir){
    if(fs::exists(workDir)){
        try { fs::remove_all(workDir); }
        catch(const std::exception& e){ std::fprintf(stderr, "%s✖ clean: %s%s\n", ansi::red, e.what(), ansi::reset); return 1; }
    }
    std::fprintf(stderr, "%s✔ work limpo: %s%s\n", ansi::green, workDir.c_str(), ansi::reset);
    return 0;
}

// ===== imprimir diretórios =====
void print_dirs(const fs::path& home, const fs::path& src, const fs::path& work, const fs::path& pkg,
                const fs::path& bin, const fs::path& log, const fs::path& reg){
    std::cout << "WBUILD_HOME: " << home << "\n"
              << "SRC_DIR:     " << src  << "\n"
              << "WORK_DIR:    " << work << "\n"
              << "PKG_DIR:     " << pkg  << "\n"
              << "BIN_DIR:     " << bin  << "\n"
              << "LOG_DIR:     " << log  << "\n"
              << "REGISTRY:    " << reg  << "\n";
}

// ===== help =====
void print_help(){
    using namespace ansi;
    std::cout<<bold<<"wbuild"<<reset<<" — source-based builder (Linux)\n"
             <<"Comandos:\n"
             <<"  help (h)\n"
             <<"  fetch (f, dl, get)       — baixa fontes (curl/git) e descompacta no WORK_DIR\n"
             <<"  patch (p)                — aplica patches (https, git+repo, diretório local)\n"
             <<"  build (b)                — hooks: [preconfig] -> [build] (verifica sha256 antes)\n"
             <<"  install (i)              — hooks: [preinstall] -> [postinstall]; registra\n"
             <<"  install-bin (ib) URL     — instala binários tar/zip direto em BIN_DIR\n"
             <<"  revdep (rdep) [path]     — roda ldd em BIN_DIR (ou path)\n"
             <<"  strip (s)  [path]        — aplica strip em BIN_DIR (ou path)\n"
             <<"  clean (c)                — apaga WORK_DIR\n"
             <<"  log (lg) <step>          — mostra caminho do log (fetch,patch,build,install,remove,...)\n"
             <<"  remove (rm)              — remove DESTDIR e executa [postremove], tira do registro\n\n"
             <<"Opções:\n"
             <<"  --recipe FILE            — receita .wbuild\n"
             <<"  --vars KEY=VAL           — sobrepor variável (pode repetir)\n"
             <<"  --strip[=true|false]     — força strip no install\n"
             <<"  --print-dirs             — mostra diretórios efetivos\n";
}

// ===== CLI =====
struct CLI {
    std::string cmd;
    std::unordered_map<std::string,std::string> vars;
    fs::path recipe;
    bool opt_strip=false;
    bool strip_set=false;
    bool print_dirs=false;
    std::vector<std::string> args;
};

CLI parse_cli(int argc, char** argv){
    CLI c; if(argc<2){ c.cmd="help"; return c; }
    c.cmd=argv[1];
    for(int i=2;i<argc;i++){
        std::string a=argv[i];
        if(a=="--recipe"&& i+1<argc){ c.recipe=argv[++i]; }
        else if(a=="--print-dirs"){ c.print_dirs=true; }
        else if(a.rfind("--vars",0)==0){
            if(i+1<argc){
                std::string kv=argv[++i];
                auto p=kv.find('='); if(p!=std::string::npos) c.vars[kv.substr(0,p)]=kv.substr(p+1);
            }
        } else if(a.rfind("--strip",0)==0){
            c.strip_set=true;
            auto eq=a.find('='); if(eq!=std::string::npos){
                std::string v=a.substr(eq+1); std::transform(v.begin(),v.end(),v.begin(),::tolower);
                c.opt_strip = !(v=="0"||v=="false"||v=="no");
            } else c.opt_strip=true;
        } else {
            c.args.push_back(a);
        }
    }
    // normalizar abreviações de comando
    auto lower=[&](std::string s){ for(auto&ch:s) ch=std::tolower(ch); return s; };
    c.cmd=lower(c.cmd);
    if(c.cmd=="h") c.cmd="help";
    else if(c.cmd=="f"||c.cmd=="dl"||c.cmd=="get") c.cmd="fetch";
    else if(c.cmd=="p") c.cmd="patch";
    else if(c.cmd=="b") c.cmd="build";
    else if(c.cmd=="i") c.cmd="install";
    else if(c.cmd=="ib") c.cmd="install-bin";
    else if(c.cmd=="rdep") c.cmd="revdep";
    else if(c.cmd=="s") c.cmd="strip";
    else if(c.cmd=="c") c.cmd="clean";
    else if(c.cmd=="lg") c.cmd="log";
    else if(c.cmd=="rm") c.cmd="remove";
    return c;
}

// ===== util: bool de string =====
bool str_true(const std::string& s){
    std::string v=s; std::transform(v.begin(),v.end(),v.begin(),::tolower);
    return (v=="1"||v=="true"||v=="yes"||v=="on");
}

// ===== preparar mapa de variáveis para expand_vars =====
std::unordered_map<std::string,std::string> build_vars(const Recipe& r, const Paths& p){
    std::unordered_map<std::string,std::string> v;
    // defaults de diretórios
    v["WBUILD_HOME"]=p.HOME.string();
    v["SRC_DIR"]=p.SRC.string();
    v["WORK_DIR"]=p.WORK.string();
    v["PKG_DIR"]=p.PKG.string();
    v["BIN_DIR"]=p.BIN.string();
    v["LOG_DIR"]=p.LOG.string();
    v["REGISTRY"]=p.REG.string();
    // da receita
    for(auto &kv: r.kv) v[kv.first]=kv.second;
    // derive comuns
    v["name"]=r.name(); v["version"]=r.version();
    return v;
}

// ===== localizar diretório de build =====
fs::path resolve_builddir(const Recipe& r, const Paths& p){
    std::string bd;
    auto it=r.kv.find("builddir"); if(it!=r.kv.end()) bd=it->second;
    if(bd.empty()) bd = (p.WORK/(r.name()+"-"+r.version())).string();
    return fs::path(bd);
}

// ===== log path para step =====
fs::path step_log(const Paths& p, const std::string& name, const std::string& step){
    return p.LOG/(name+"-"+step+".log");
}

// ===== instalar binários prontos em BIN_DIR =====
int install_bin_url(const std::string& url, const Paths& p){
    ensure_dirs(p);
    fs::path sums = p.WORK/"sha256sums.txt";
    FetchInfo info;
    int rc = fetch_source_one(url, p.SRC, p.WORK, p.LOG, sums, info);
    if(rc!=0) return rc;
    // copiar tudo que for executável para BIN_DIR se viável
    fs::path log = step_log(p, "install-bin", "install");
    std::string cmd = "bash -lc 'set -e; "
                      "d=\""+p.WORK.string()+"\"; "
                      "find \"$d\" -type f -perm -111 -exec cp -a {} \""+p.BIN.string()+"/\" \\;'";
    rc = exec_cmd(cmd, log).code;
    if(rc==0) std::fprintf(stderr, "%s✔ install-bin concluído. Binários em %s%s\n", ansi::green, p.BIN.c_str(), ansi::reset);
    else std::fprintf(stderr, "%s✖ install-bin falhou. Ver log: %s%s\n", ansi::red, log.c_str(), ansi::reset);
    return rc;
}

// ===== MAIN =====
int main(int argc, char** argv){
    CLI cli = parse_cli(argc, argv);

    if(cli.cmd=="help"||cli.cmd.empty()){
        print_help();
        return 0;
    }

    // Carregar recipe (quando necessário)
    Recipe rec;
    if(cli.cmd!="clean" && cli.cmd!="revdep" && cli.cmd!="strip" && cli.cmd!="help" && cli.cmd!="install-bin" && cli.cmd!="log" && cli.cmd!="remove"){
        if(cli.recipe.empty()){ std::fprintf(stderr, "%sUse --recipe FILE%s\n", ansi::yellow, ansi::reset); return 1; }
    }
    if(!cli.recipe.empty()){
        try{ rec = parse_recipe(cli.recipe); }
        catch(const std::exception& e){ std::fprintf(stderr, "%s✖ %s%s\n", ansi::red, e.what(), ansi::reset); return 1; }
    }

    // Paths + variáveis
    Paths paths = make_paths(cli.vars);
    ensure_dirs(paths);
    if(cli.print_dirs){
        print_dirs(paths.HOME, paths.SRC, paths.WORK, paths.PKG, paths.BIN, paths.LOG, paths.REG);
    }

    auto vars = build_vars(rec, paths);
    // aplicar overrides de CLI (--vars)
    for(auto &kv: cli.vars) vars[kv.first]=kv.second;

    // ===== Dispatcher =====
    if(cli.cmd=="fetch"){
        std::string sources = vars.count("source")? expand_vars(vars["source"], vars) : "";
        if(sources.empty()){ std::fprintf(stderr, "%s✖ recipe sem 'source'%s\n", ansi::red, ansi::reset); return 1; }
        fs::path sums = paths.WORK/"sha256sums.txt";
        FetchInfo info;
        int rc = fetch_source(sources, paths.SRC, paths.WORK, paths.LOG, sums, info);
        if(rc!=0) return rc;

        // se tiver sha256 na recipe e for um único artifact URL, verifica também contra o arquivo baixado
        if(rec.kv.count("sha256")){
            std::string url = expand_vars(vars["source"], vars);
            if(url.find(' ')==std::string::npos && url.rfind("git+",0)!=0){
                fs::path artifact = paths.SRC / fs::path(url).filename();
                rc = verify_sha256_pair(artifact, rec.kv.at("sha256"));
                if(rc!=0) return rc;
            }
        }
        std::fprintf(stderr, "%s✔ fetch concluído.%s\n", ansi::green, ansi::reset);
        return 0;
    }

    if(cli.cmd=="patch"){
        fs::path builddir = resolve_builddir(rec, paths);
        if(!fs::exists(builddir)){ std::fprintf(stderr, "%s✖ builddir não existe: %s%s\n", ansi::red, builddir.c_str(), ansi::reset); return 1; }
        std::string patches = vars.count("patches")? expand_vars(vars["patches"], vars) : "";
        int rc = apply_patches(patches, builddir, paths.LOG);
        return rc;
    }

    if(cli.cmd=="build"){
        fs::path builddir = resolve_builddir(rec, paths);
        // Verificação automática de sha256 antes do build
        fs::path sums = paths.WORK/"sha256sums.txt";
        int vrc = verify_all_sha256(sums);
        if(vrc!=0){ std::fprintf(stderr, "%s✖ verificação sha256 falhou; abortando build%s\n", ansi::red, ansi::reset); return vrc; }
        // Verificação adicional: sha256=... em recipe (quando aplicável)
        if(rec.kv.count("sha256") && rec.kv.count("source")){
            std::string url = expand_vars(vars["source"], vars);
            if(url.find(' ')==std::string::npos && url.rfind("git+",0)!=0){
                fs::path artifact = paths.SRC / fs::path(url).filename();
                vrc = verify_sha256_pair(artifact, rec.kv.at("sha256"));
                if(vrc!=0) return vrc;
            }
        }
        // Hooks
        int rc=0;
        rc = run_section(rec.preconfig, vars, step_log(paths, rec.name(), "build-preconfig"), "preconfig");
        if(rc!=0) return rc;
        rc = run_section(rec.build, vars, step_log(paths, rec.name(), "build"), "build");
        return rc;
    }

    if(cli.cmd=="install"){
        fs::path builddir = resolve_builddir(rec, paths);
        std::string destdir = vars.count("destdir")? expand_vars(vars["destdir"], vars) : (paths.WORK/"dest").string();

        // hooks preinstall -> postinstall
        int rc=0;
        vars["destdir"]=destdir; // garantir variáveis expandidas nos hooks
        rc = run_section(rec.preinstall, vars, step_log(paths, rec.name(), "install-pre"), "preinstall");
        if(rc!=0) return rc;

        // strip (se pedido)
        bool do_strip = cli.strip_set? cli.opt_strip : (rec.kv.count("strip")? str_true(expand_vars(rec.kv.at("strip"),vars)) : false);
        if(do_strip){
            rc = run_strip(destdir, paths.LOG);
            if(rc!=0) return rc;
        }

        rc = run_section(rec.postinstall, vars, step_log(paths, rec.name(), "install-post"), "postinstall");
        if(rc!=0) return rc;

        // Registrar: pegar primeiro sha256 de WORK/sha256sums.txt se existir
        std::string reg_sha="-";
        fs::path sums = paths.WORK/"sha256sums.txt";
        if(fs::exists(sums)){
            std::istringstream ss(read_file(sums)); std::string ln;
            if(std::getline(ss,ln)){
                size_t sep=ln.find("  "); if(sep!=std::string::npos) reg_sha = ln.substr(0,sep);
            }
        } else if(rec.kv.count("sha256")){
            reg_sha = rec.kv.at("sha256");
        }
        registry_add(paths.REG, {rec.name(), rec.version(), now_iso(), reg_sha});
        std::fprintf(stderr, "%s✔ install concluído. Registrado %s|%s%s\n", ansi::green, rec.name().c_str(), rec.version().c_str(), ansi::reset);
        return 0;
    }

    if(cli.cmd=="install-bin"){
        if(cli.args.empty()){ std::fprintf(stderr,"%s✖ informe URL do pacote binário%s\n", ansi::red, ansi::reset); return 1; }
        return install_bin_url(cli.args[0], paths);
    }

    if(cli.cmd=="revdep"){
        fs::path target = paths.BIN;
        if(!cli.args.empty()) target = cli.args[0];
        return run_revdep(target, paths.LOG);
    }

    if(cli.cmd=="strip"){
        fs::path target = paths.BIN;
        if(!cli.args.empty()) target = cli.args[0];
        return run_strip(target, paths.LOG);
    }

    if(cli.cmd=="clean"){
        return run_clean(paths.WORK);
    }

    if(cli.cmd=="log"){
        if(!cli.recipe.empty()) {
            // se tiver recipe, usa nome do pacote
            std::string step = cli.args.empty()?"build":cli.args[0];
            std::cout << step_log(paths, rec.name(), step) << "\n";
        } else {
            // sem recipe: passo genérico
            std::string step = cli.args.empty()?"build":cli.args[0];
            std::cout << (paths.LOG/(step+".log")) << "\n";
        }
        return 0;
    }

    if(cli.cmd=="remove"){
        // remove DESTDIR e roda [postremove]
        if(cli.recipe.empty()){ std::fprintf(stderr, "%s✖ --recipe é necessário para remove%s\n", ansi::red, ansi::reset); return 1; }
        std::string destdir = vars.count("destdir")? expand_vars(vars["destdir"], vars) : (paths.WORK/"dest").string();
        fs::path d = destdir;
        fs::path log = step_log(paths, rec.name(), "remove");
        if(fs::exists(d)){
            try{ fs::remove_all(d); }
            catch(const std::exception& e){ std::fprintf(stderr,"%s✖ remove: %s%s\n", ansi::red, e.what(), ansi::reset); return 1; }
        }
        int rc = run_section(rec.postremove, vars, log, "postremove");
        if(rc!=0) return rc;
        registry_remove(paths.REG, rec.name());
        std::fprintf(stderr, "%s✔ remove concluído. Pacote %s removido do registro.%s\n", ansi::green, rec.name().c_str(), ansi::reset);
        return 0;
    }

    // comando desconhecido
    std::fprintf(stderr, "%s✖ comando desconhecido. Use 'wbuild help'%s\n", ansi::red, ansi::reset);
    return 1;
}
