/*
 * wbuild — ferramenta de build baseada em sources (Linux)
 * Linguagem: C++17 (single-file)
 * Compilação: g++ -std=c++17 -O2 -pthread -o wbuild wbuild.cpp
 * Dependências externas (em runtime, chamadas via shell):
 *   curl, git, tar, unzip (ou 7z), xz, gzip, bzip2, zstd, patch, fakeroot, strip, ldd, file, find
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
 *      ${REGISTRY}    (default ${WBUILD_HOME}/registry.json)
 *  - Subcomandos (com abreviações):
 *      help (h) — ajuda
 *      fetch (f, dl, get) — baixa (curl/git) e descompacta no WORK_DIR
 *      patch (p) — aplica patches (https://, git, ou diretório local)
 *      build (b) — executa hooks: preconfig -> build
 *      install (i) — executa hooks: preinstall -> postinstall; suporte DESTDIR/fakeroot
 *      install-bin (ib) — instala binários pré-compilados (tar/zip) direto no BIN_DIR
 *      revdep (rdep) — verificador simples de dependências (ldd)
 *      clean (c) — limpa diretórios de trabalho (work)
 *      strip (s) — roda strip nos binários com opção --strip
 *      log (lg) — mostra caminho dos logs ou segue um arquivo
 *
 *  - Recipe (.wbuild): formato ini-like minimalista, com variáveis e hooks:
 *     # Exemplo de arquivo: mypkg.wbuild
 *     name=mypkg
 *     version=1.2.3
 *     source=https://example.org/mypkg-1.2.3.tar.gz
 *     patches=https://example.org/fix1.patch, ./patches, git+https://github.com/user/repo.git#branch
 *     destdir=${WORK_DIR}/dest
 *     builddir=${WORK_DIR}/build/mypkg-${version}
 *     strip=true
 *     [preconfig]
 *     ./configure --prefix=/usr
 *     [build]
 *     make -j$(nproc)
 *     [preinstall]
 *     make DESTDIR=${destdir} install
 *     [postinstall]
 *     find ${destdir} -type f -name "*.so*" -exec /sbin/ldconfig -vN -r ${destdir} \; || true
 *
 *  - Registro: registry.json mantém entradas instaladas {name, version, files(optional), time}
 *  - Logs: cada etapa grava em ${LOG_DIR}/<name>-<step>.log
 *  - Cores e spinner: ANSI + thread
 *
 * Observações: este é um utilitário de orquestração. Segurança: comandos da recipe são executados via shell.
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
    constexpr const char* reset = "\033[0m";
    constexpr const char* bold = "\033[1m";
    constexpr const char* dim = "\033[2m";
    constexpr const char* red = "\033[31m";
    constexpr const char* green = "\033[32m";
    constexpr const char* yellow = "\033[33m";
    constexpr const char* blue = "\033[34m";
    constexpr const char* magenta = "\033[35m";
    constexpr const char* cyan = "\033[36m";
    constexpr const char* gray = "\033[90m";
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

// ===== Util: Exec comando com logging =====
struct ExecResult { int code; std::string stdout_s; std::string stderr_s; };

ExecResult exec_cmd(const std::string& cmd, const fs::path& logFile){
    std::string full = cmd + " 1>" + logFile.string() + " 2>&1";
    int code = std::system(full.c_str());
    return {code, "", ""};
}

// ===== Util: ler arquivo inteiro =====
std::string read_file(const fs::path& p){ std::ifstream f(p); std::ostringstream ss; ss<<f.rdbuf(); return ss.str(); }
void write_file(const fs::path& p, const std::string& s){ fs::create_directories(p.parent_path()); std::ofstream f(p); f<<s; }

// ===== Variáveis expansíveis =====
std::string expand_vars(const std::string& in, const std::unordered_map<std::string,std::string>& vars){
    std::string out = in;
    std::regex re(R"(\$\{([A-Za-z0-9_\.]+)\})");
    std::smatch m;
    std::string res; res.reserve(out.size()*1.2);
    auto begin = out.cbegin();
    while(std::regex_search(begin, out.cend(), m, re)){
        res.append(m.prefix().first, m.prefix().second);
        auto key = m[1].str();
        auto it = vars.find(key);
        if(it!=vars.end()) res += it->second; else {
            const char* env = std::getenv(key.c_str());
            if(env) res += env; else res += m[0].str();
        }
        begin = m.suffix().first;
    }
    res.append(begin, out.cend());
    return res;
}

// ===== Parser simples de recipe INI-like =====
struct Recipe {
    std::unordered_map<std::string,std::string> kv;
    std::vector<std::string> preconfig, build, preinstall, postinstall;
    std::string name() const { auto it=kv.find("name"); return it==kv.end()?"pkg":it->second; }
    std::string version() const { auto it=kv.find("version"); return it==kv.end()?"0":it->second; }
};

Recipe parse_recipe(const fs::path& file){
    Recipe r; std::ifstream f(file); std::string line; std::string section;
    if(!f) throw std::runtime_error("Não foi possível abrir recipe " + file.string());
    while(std::getline(f,line)){
        if(line.size()>0 && (line.back()=='\r' || line.back()=='\n')) while(!line.empty() && (line.back()=='\r' || line.back()=='\n')) line.pop_back();
        std::string s=line; // trim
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
        }
    }
    return r;
}

// ===== Helpers de diretórios padrão =====
struct Paths {
    fs::path HOME, SRC, WORK, PKG, BIN, LOG, REG;
};

Paths make_paths(const std::unordered_map<std::string,std::string>& vars){
    auto get=[&](const std::string& k, const std::string& def){ auto it=vars.find(k); if(it!=vars.end()) return fs::path(it->second); const char* e=getenv(k.c_str()); if(e) return fs::path(e); return fs::path(def); };
    fs::path WBUILD_HOME = get("WBUILD_HOME", (fs::path(getenv("HOME")?getenv("HOME"):"/")/".cache"/"wbuild").string());
    Paths p;
    p.HOME=WBUILD_HOME;
    p.SRC = get("SRC_DIR", (WBUILD_HOME/"sources").string());
    p.WORK= get("WORK_DIR",(WBUILD_HOME/"work").string());
    p.PKG = get("PKG_DIR", (WBUILD_HOME/"packages").string());
    p.BIN = get("BIN_DIR", (WBUILD_HOME/"bin").string());
    p.LOG = get("LOG_DIR", (WBUILD_HOME/"logs").string());
    p.REG = get("REGISTRY", (WBUILD_HOME/"registry.json").string());
    return p;
}

void ensure_dirs(const Paths& p){ fs::create_directories(p.SRC); fs::create_directories(p.WORK); fs::create_directories(p.PKG); fs::create_directories(p.BIN); fs::create_directories(p.LOG); fs::create_directories(p.HOME); fs::create_directories(p.REG.parent_path()); }

// ===== Registro simples em JSON (mínimo) =====
struct RegItem { std::string name; std::string version; std::string time; };

std::vector<RegItem> load_registry(const fs::path& reg){
    std::vector<RegItem> v; if(!fs::exists(reg)) return v; auto s=read_file(reg);
    // parsing tosco: linhas como name|version|time
    std::istringstream ss(s); std::string line; while(std::getline(ss,line)){ if(line.empty()) continue; auto a=line.find('|'); auto b=line.find('|',a+1); if(a!=std::string::npos && b!=std::string::npos) v.push_back({line.substr(0,a),line.substr(a+1,b-a-1),line.substr(b+1)}); }
    return v;
}

void save_registry(const fs::path& reg, const std::vector<RegItem>& v){ std::ostringstream ss; for(auto &x:v) ss<<x.name<<"|"<<x.version<<"|"<<x.time<<"\n"; write_file(reg, ss.str()); }

void registry_add(const fs::path& reg, const RegItem& item){ auto v=load_registry(reg); v.push_back(item); save_registry(reg,v); }

std::string now_iso(){ std::time_t t=std::time(nullptr); char buf[64]; std::strftime(buf,sizeof(buf),"%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t)); return buf; }

// ===== Helper: executar lista de comandos de seção =====
int run_section(const std::vector<std::string>& cmds, const std::unordered_map<std::string,std::string>& vars, const fs::path& logPath, const std::string& step){
    if(cmds.empty()) return 0;
    fs::path lf = logPath; fs::create_directories(lf.parent_path());
    int rc=0; size_t i=0; for(const auto& raw:cmds){
        std::string cmd = expand_vars(raw, vars);
        Spinner sp; sp.start("Executando ("+step+") "+std::to_string(++i)+"/"+std::to_string(cmds.size()));
        write_file(lf, "# "+cmd+"\n");
        rc = exec_cmd(cmd, lf).code;
        sp.stop();
        if(rc!=0){ std::fprintf(stderr, "%s✖ Falha em '%s' (rc=%d). Ver log: %s%s\n", ansi::red, cmd.c_str(), rc, lf.c_str(), ansi::reset); return rc; }
    }
    std::fprintf(stderr, "%s✔ %s concluído. Log: %s%s\n", ansi::green, step.c_str(), lf.c_str(), ansi::reset);
    return 0;
}

// ===== Download (curl/git) =====
int fetch_source(const std::string& url, const fs::path& srcDir, const fs::path& workDir, const fs::path& logDir){
    fs::create_directories(srcDir); fs::create_directories(workDir);
    fs::path log = logDir/"fetch.log";
    std::string u=url;
    if(u.rfind("git+",0)==0) u = u.substr(4);

    if(u.rfind("git://",0)==0 || u.rfind("https://",0)==0 || u.rfind("ssh://",0)==0){
        if(u.find(".git")!=std::string::npos){
            // git clone (ou pull)
            std::string repoName = fs::path(u).stem().string();
            fs::path dest = srcDir/repoName;
            std::string cmd;
            if(fs::exists(dest/(".git"))) cmd = "git -C '"+dest.string()+"' pull --ff-only";
            else cmd = "git clone --depth=1 '"+u+"' '"+dest.string()+"'";
            int rc=exec_cmd(cmd, log).code; if(rc!=0) return rc;
            // copiar ao work
            fs::path w = workDir/repoName; if(fs::exists(w)) fs::remove_all(w); std::string cpcmd = "cp -a '"+dest.string()+"' '"+w.string()+"'"; return std::system(cpcmd.c_str());
        }
    }

    // arquivo via curl
    fs::path dest = srcDir / fs::path(u).filename();
    std::string cmd = "curl -L --fail -o '"+dest.string()+"' '"+u+"'";
    int rc = exec_cmd(cmd, log).code; if(rc!=0) return rc;

    // descompactar em work
    fs::create_directories(workDir);
    std::string f = dest.string();
    std::string ext = dest.extension().string();

    std::string unpack;
    if(f.size()>=7 && f.substr(f.size()-7)==".tar.gz") unpack = "tar -xzf '"+f+"' -C '"+workDir.string()+"'";
    else if(f.size()>=8 && f.substr(f.size()-8)==".tar.bz2") unpack = "tar -xjf '"+f+"' -C '"+workDir.string()+"'";
    else if(f.size()>=8 && f.substr(f.size()-8)==".tar.xz") unpack = "tar -xJf '"+f+"' -C '"+workDir.string()+"'";
    else if(f.size()>=8 && f.substr(f.size()-8)==".tar.zst") unpack = "tar --zstd -xf '"+f+"' -C '"+workDir.string()+"'";
    else if(ext==".zip") unpack = "unzip -q '"+f+"' -d '"+workDir.string()+"'";
    else if(ext==".gz") unpack = "mkdir -p '"+workDir.string()+"' && gunzip -c '"+f+"' > '"+(workDir/(dest.stem())).string()+"'";
    else if(ext==".xz") unpack = "mkdir -p '"+workDir.string()+"' && xz -dc '"+f+"' > '"+(workDir/(dest.stem())).string()+"'";
    else if(ext==".bz2") unpack = "mkdir -p '"+workDir.string()+"' && bzip2 -dc '"+f+"' > '"+(workDir/(dest.stem())).string()+"'";
    else unpack = "cp -a '"+f+"' '"+workDir.string()+"/'";

    return exec_cmd(unpack, log).code;
}

// ===== Aplicar patches =====
int apply_patches(const std::string& patches, const fs::path& cwd, const fs::path& logDir){
    if(patches.empty()) return 0;
    fs::path log = logDir/"patch.log";
    // separados por vírgula
    std::stringstream ss(patches); std::string item; int rc=0;
    while(std::getline(ss,item,',')){
        auto trim=[](std::string &x){ size_t a=x.find_first_not_of(" \t"); size_t b=x.find_last_not_of(" \t"); if(a==std::string::npos) x.clear(); else x = x.substr(a,b-a+1); };
        trim(item); if(item.empty()) continue;
        if(item.rfind("git+",0)==0){ // repo de patches
            std::string url=item.substr(4);
            fs::path tmp = cwd/".wbuild-patches"; if(fs::exists(tmp)) fs::remove_all(tmp);
            std::string cmd = "git clone --depth=1 '"+url+"' '"+tmp.string()+"'";
            rc=exec_cmd(cmd, log).code; if(rc!=0) return rc;
            for(auto &p: fs::recursive_directory_iterator(tmp)){
                if(p.is_regular_file() && p.path().extension()==".patch"){
                    std::string pcmd = "patch -p1 --forward < '"+p.path().string()+"'";
                    rc=exec_cmd("bash -lc 'cd '"+cwd.string()+"' && "+pcmd+"'", log).code; if(rc!=0) return rc;
                }
            }
        } else if(item.rfind("http://",0)==0 || item.rfind("https://",0)==0){
            fs::path tmp = cwd/".wbuild-remote.patch";
            std::string cmd = "curl -L --fail -o '"+tmp.string()+"' '"+item+"'";
            rc=exec_cmd(cmd, log).code; if(rc!=0) return rc;
            rc=exec_cmd("bash -lc 'cd '"+cwd.string()+"' && patch -p1 --forward < '"+tmp.string()+"''", log).code; if(rc!=0) return rc;
        } else {
            fs::path dir = fs::absolute(item);
            if(fs::is_directory(dir)){
                for(auto &p: fs::directory_iterator(dir)){
                    if(p.is_regular_file() && p.path().extension()==".patch"){
                        std::string pcmd = "patch -p1 --forward < '"+p.path().string()+"'";
                        rc=exec_cmd("bash -lc 'cd '"+cwd.string()+"' && "+pcmd+"'", log).code; if(rc!=0) return rc;
                    }
                }
            } else if(fs::is_regular_file(dir)){
                rc=exec_cmd("bash -lc 'cd '"+cwd.string()+"' && patch -p1 --forward < '"+dir.string()+"''", log).code; if(rc!=0) return rc;
            }
        }
    }
    std::fprintf(stderr, "%s✔ patches aplicados.%s\n", ansi::green, ansi::reset);
    return 0;
}

// ===== Revdep simples =====
int revdep_scan(const fs::path& root){
    int missing=0;
    for(auto &p: fs::recursive_directory_iterator(root)){
        if(p.is_regular_file()){
            std::string f=p.path().string();
            // usa 'file' para identificar executáveis ou libs ELF
            std::string check = "sh -c \"file '"+f+"' | grep -q ELF\"";
            int rc = std::system(check.c_str());
            if(rc==0){
                std::string cmd = "ldd '"+f+"' 2>/dev/null | grep 'not found' || true";
                FILE* pipe = popen(cmd.c_str(), "r");
                if(pipe){ char buf[4096]; std::string out; while(fgets(buf,sizeof(buf),pipe)) out+=buf; pclose(pipe); if(!out.empty()){ ++missing; std::fprintf(stdout, "%s%s\n%s%s\n", ansi::yellow, f.c_str(), out.c_str(), ansi::reset); } }
            }
        }
    }
    if(missing==0) std::fprintf(stderr, "%s✔ revdep OK%s\n", ansi::green, ansi::reset);
    else std::fprintf(stderr, "%s✖ revdep: %d binários/Libs com faltas%s\n", ansi::red, missing, ansi::reset);
    return 0;
}

// ===== Strip util =====
int strip_binaries(const fs::path& root){
    int count=0;
    for(auto &p: fs::recursive_directory_iterator(root)){
        if(p.is_regular_file()){
            std::string f=p.path().string();
            std::string check = "sh -c \"file '"+f+"' | grep -q ELF\"";
            int rc = std::system(check.c_str());
            if(rc==0){ rc = std::system(("strip '"+f+"' 2>/dev/null").c_str()); if(rc==0) ++count; }
        }
    }
    std::fprintf(stderr, "%s✔ strip aplicado em %d artefatos%s\n", ansi::green, count, ansi::reset);
    return 0;
}

// ===== CLI =====
void print_help(){
    using namespace ansi;
    std::cout<<bold<<"wbuild"<<reset<<" — source-based builder (Linux)\n"
             <<"Uso: wbuild <comando> [opções] [--vars VAR=VAL ...] [--recipe caminho.wbuild]\n\n"
             <<"Comandos (abreviações):\n"
             <<"  help (h)                 — esta ajuda\n"
             <<"  fetch (f, dl, get)      — baixar fonte/artefatos e descompactar\n"
             <<"  patch (p)               — aplicar patches (https, git, diretório)\n"
             <<"  build (b)               — hooks: [preconfig] -> [build]\n"
             <<"  install (i)             — hooks: [preinstall] -> [postinstall] + registro\n"
             <<"  install-bin (ib) URL    — instala binários (tar/zip) em BIN_DIR\n"
             <<"  revdep (rdep)           — verificação de dependências ELF (ldd)\n"
             <<"  strip (s) [path]        — aplica strip em BIN_DIR ou path\n"
             <<"  clean (c)               — remove WORK_DIR\n"
             <<"  log (lg) [step]         — mostra caminho do log do step\n\n"
             <<"Opções gerais:\n"
             <<"  --recipe FILE           — caminho do recipe .wbuild\n"
             <<"  --strip[=true|false]    — aplicar strip no install\n"
             <<"  --vars K=V              — define/override variável (repetível)\n"
             <<"  --print-dirs            — mostra diretórios resolvidos\n\n"
             <<"Variáveis padrão expansíveis: WBUILD_HOME, SRC_DIR, WORK_DIR, PKG_DIR, BIN_DIR, LOG_DIR, REGISTRY, destdir, builddir, name, version, source, patches\n";
}

struct CLI { std::string cmd; std::unordered_map<std::string,std::string> vars; fs::path recipe; bool opt_strip=false; bool strip_set=false; bool print_dirs=false; std::vector<std::string> args; };

CLI parse_cli(int argc, char** argv){
    CLI c; if(argc<2){ c.cmd="help"; return c; }
    c.cmd=argv[1];
    for(int i=2;i<argc;i++){
        std::string a=argv[i];
        if(a=="--recipe"&& i+1<argc){ c.recipe=argv[++i]; }
        else if(a.rfind("--vars",0)==0){ if(i+1<argc){ std::string kv=argv[++i]; auto p=kv.find('='); if(p!=std::string::npos) c.vars[kv.substr(0,p)]=kv.substr(p+1); } }
        else if(a.rfind("--strip",0)==0){ c.strip_set=true; if(a.find('=')!=std::string::npos){ c.opt_strip = (a.substr(a.find('=')+1)!="false"); } else c.opt_strip=true; }
        else if(a=="--print-dirs"){ c.print_dirs=true; }
        else c.args.push_back(a);
    }
    return c;
}

// ===== Main workflow =====
int main(int argc, char** argv){
    std::ios::sync_with_stdio(false);
    auto cli = parse_cli(argc, argv);
    auto fail=[&](const std::string& m){ std::fprintf(stderr, "%s%s%s\n", ansi::red, m.c_str(), ansi::reset); return 1; };
    auto ok=[&](const std::string& m){ std::fprintf(stderr, "%s%s%s\n", ansi::green, m.c_str(), ansi::reset); return 0; };

    if(cli.cmd=="help" || cli.cmd=="h" || cli.cmd=="--help" || cli.cmd=="-h"){ print_help(); return 0; }

    fs::path recipe = cli.recipe.empty() ? fs::current_path()/"recipe.wbuild" : cli.recipe;
    Recipe r; if(fs::exists(recipe)) r=parse_recipe(recipe);

    // montar mapa de variáveis base
    std::unordered_map<std::string,std::string> vars;
    auto add=[&](const std::string& k, const std::string& v){ if(!v.empty()) vars[k]=v; };
    // defaults
    Paths pd = make_paths({}); ensure_dirs(pd);
    add("WBUILD_HOME", pd.HOME.string()); add("SRC_DIR",pd.SRC.string()); add("WORK_DIR",pd.WORK.string()); add("PKG_DIR",pd.PKG.string()); add("BIN_DIR",pd.BIN.string()); add("LOG_DIR",pd.LOG.string()); add("REGISTRY",pd.REG.string());
    add("name", r.name()); add("version", r.version());
    // valores da recipe
    for(auto &kv : r.kv) vars[kv.first]=expand_vars(kv.second, vars);
    // overrides CLI
    for(auto &kv : cli.vars) vars[kv.first]=kv.second;

    Paths p = make_paths(vars); ensure_dirs(p); // re-resolve após overrides

    if(cli.print_dirs){
        std::cout<<"WBUILD_HOME="<<p.HOME<<"\nSRC_DIR="<<p.SRC<<"\nWORK_DIR="<<p.WORK<<"\nPKG_DIR="<<p.PKG<<"\nBIN_DIR="<<p.BIN<<"\nLOG_DIR="<<p.LOG<<"\nREGISTRY="<<p.REG<<"\n";
    }

    // strip option precedence
    bool do_strip = cli.strip_set ? cli.opt_strip : (vars.count("strip")? (vars["strip"]!="false" && vars["strip"]!="0"): false);

    auto step_log=[&](const std::string& step){ return p.LOG/(r.name()+"-"+step+".log"); };

    auto is_abbrev=[&](std::initializer_list<const char*> xs){ for(auto s:xs){ if(cli.cmd==s) return true; } return false; };

    if(is_abbrev({"fetch","f","dl","get"})){
        auto it=r.kv.find("source"); if(it==r.kv.end()) return fail("Recipe sem 'source='");
        int rc = fetch_source(expand_vars(it->second, vars), p.SRC, p.WORK, p.LOG);
        return rc==0? ok("fetch ok"):1;
    }

    if(is_abbrev({"patch","p"})){
        auto srcdir = r.kv.count("builddir")? fs::path(expand_vars(r.kv.at("builddir"), vars)) : p.WORK;
        int rc = apply_patches(r.kv.count("patches")? expand_vars(r.kv.at("patches"), vars):"", srcdir, p.LOG);
        return rc==0? ok("patch ok"):1;
    }

    if(is_abbrev({"build","b"})){
        auto bdir = r.kv.count("builddir")? fs::path(expand_vars(r.kv.at("builddir"), vars)) : p.WORK;
        fs::create_directories(bdir);
        int rc=0;
        rc = run_section(r.preconfig, vars, step_log("preconfig"), "preconfig"); if(rc) return rc;
        rc = run_section(r.build, vars, step_log("build"), "build"); if(rc) return rc;
        return ok("build ok");
    }

    if(is_abbrev({"install","i"})){
        auto dest = r.kv.count("destdir")? fs::path(expand_vars(r.kv.at("destdir"), vars)) : (p.WORK/"dest");
        fs::create_directories(dest);
        int rc=0;
        rc = run_section(r.preinstall, vars, step_log("preinstall"), "preinstall"); if(rc) return rc;
        if(do_strip) strip_binaries(dest);
        rc = run_section(r.postinstall, vars, step_log("postinstall"), "postinstall"); if(rc) return rc;
        // registrar
        registry_add(p.REG, {r.name(), r.version(), now_iso()});
        std::fprintf(stderr, "%s✔ instalado (name=%s version=%s destdir=%s)%s\n", ansi::green, r.name().c_str(), r.version().c_str(), dest.c_str(), ansi::reset);
        return 0;
    }

    if(is_abbrev({"install-bin","ib"})){
        if(cli.args.empty()) return fail("instalar-bin precisa de URL");
        std::string url = cli.args[0];
        fs::path tmpw = p.WORK/"binpkg"; if(fs::exists(tmpw)) fs::remove_all(tmpw); fs::create_directories(tmpw);
        int rc = fetch_source(url, p.SRC, tmpw, p.LOG); if(rc) return rc;
        // mover tudo que parecer binário para BIN_DIR
        for(auto &e: fs::recursive_directory_iterator(tmpw)){
            if(e.is_regular_file()){
                std::string f=e.path().string();
                std::string check = "sh -c \"file '"+f+"' | grep -q ELF\"";
                if(std::system(check.c_str())==0){ fs::create_directories(p.BIN); fs::copy_file(e.path(), p.BIN/e.path().filename(), fs::copy_options::overwrite_existing); }
            }
        }
        if(do_strip) strip_binaries(p.BIN);
        registry_add(p.REG, {r.name().empty()?"binpkg":r.name(), r.version().empty()?"0":r.version(), now_iso()});
        return ok("install-bin ok");
    }

    if(is_abbrev({"revdep","rdep"})){
        fs::path root = (cli.args.empty()? p.BIN : fs::path(cli.args[0]));
        return revdep_scan(root);
    }

    if(is_abbrev({"strip","s"})){
        fs::path root = (cli.args.empty()? p.BIN : fs::path(cli.args[0]));
        return strip_binaries(root);
    }

    if(is_abbrev({"clean","c"})){
        if(fs::exists(p.WORK)) fs::remove_all(p.WORK);
        return ok("WORK_DIR limpo");
    }

    if(is_abbrev({"log","lg"})){
        std::string step = cli.args.empty()?"build":cli.args[0];
        std::cout << (p.LOG/(r.name()+"-"+step+".log")) << "\n";
        return 0;
    }

    return fail("Comando desconhecido. Use 'wbuild help'.");
}
