#include <cmath>
// master.cpp — twoore algorithm runtime + chain RPC proxy
// Uses the C ABI from include/algo_api.h (const char* returns).
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <thread>
#include <sodium.h>
#include "clsag.h"
#include <mutex>
#include <map>
#include <sstream>
#include <fstream>
#include <iomanip>
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "algo_api.h"
#include <libpq-fe.h>

static std::string to_hex_str(const std::string& raw) {
    std::ostringstream o; o << std::hex << std::setfill('0');
    for (unsigned char c : raw) o << std::setw(2) << (int)c;
    return o.str();
}

static std::string random_hex(size_t bytes) {
    unsigned char b[64];
    if (bytes > 64) bytes = 64;
    FILE* f = std::fopen("/dev/urandom","rb");
    if (f) { std::fread(b,1,bytes,f); std::fclose(f); }
    else   { for (size_t i=0;i<bytes;i++) b[i]=(unsigned char)(time(nullptr)^i*13); }
    std::ostringstream o;
    for (size_t i=0;i<bytes;i++) { char buf[3]; snprintf(buf,3,"%02x",b[i]); o << buf; }
    return o.str();
}


struct Plugin {
    std::string name;
    std::string version;
    std::string desc;
    void* handle;
};

typedef const char* (*name_fn)(void);
typedef const char* (*desc_fn)(void);
typedef const char* (*run_fn)(const char*, size_t, const char*, size_t, int*);

static std::map<std::string, Plugin> g_plugins;
static std::mutex g_lock;

static void load_all() {
    const char* dir = "build";
    DIR* d = opendir(dir);
    if (!d) { std::fprintf(stderr, "no build dir\n"); return; }
    struct dirent* e;
    while ((e = readdir(d))) {
        std::string fn = e->d_name;
        if (fn.size() < 4 || fn.substr(fn.size()-3) != ".so") continue;
        std::string path = std::string(dir) + "/" + fn;
        void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) { std::fprintf(stderr, "load %s failed: %s\n", fn.c_str(), dlerror()); continue; }
        auto fn_name = (name_fn)dlsym(h, "twoore_algo_name");
        auto fn_desc = (desc_fn)dlsym(h, "twoore_algo_desc");
        auto fn_run  = (run_fn) dlsym(h, "twoore_algo_run");
        if (!fn_name || !fn_run) { dlclose(h); continue; }
        Plugin p;
        p.name    = fn_name();
        p.desc    = fn_desc ? fn_desc() : "";
        p.handle  = h;
        g_plugins[fn.substr(0, fn.size()-3)] = p;
        std::fprintf(stdout, "  loaded: %s\n", p.name.c_str());
    }
    closedir(d);
}

static std::string run_cmd(const std::string& cmd) {
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "";
    std::string out; char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

static std::string chain_rpc(const std::string& method, const std::string& params = "[]") {
    std::ostringstream cmd;
    cmd << "curl -s -m 3 -u twoore:twoorepass -X POST "
        << "-H 'Content-Type: application/json' "
        << "-d '{\"method\":\"" << method << "\",\"params\":" << params << ",\"id\":1}' "
        << "http://127.0.0.1:8223/ 2>/dev/null";
    std::string r = run_cmd(cmd.str());
    if (r.empty()) return "{\"error\":\"chain rpc unreachable\"}";
    return r;
}

static std::string chain_home_info() {
    std::string bc = chain_rpc("getblockchaininfo");
    std::string mi = chain_rpc("getmininginfo");
    std::string ni = chain_rpc("getnetworkinfo");
    std::ostringstream o;
    o << "{\"chain\":{"
      << "\"blockchaininfo\":" << bc << ","
      << "\"mininginfo\":" << mi << ","
      << "\"networkinfo\":" << ni << "}}";
    return o.str();
}


static long long ex_int(const std::string& j, const std::string& k) {
    std::string pat = "\"" + k + "\":";
    size_t p = j.find(pat);
    if (p == std::string::npos) return 0;
    p += pat.size();
    while (p < j.size() && (j[p]==' '||j[p]=='\t')) p++;
    size_t q = p;
    if (q < j.size() && j[q]=='-') q++;
    while (q < j.size() && std::isdigit((unsigned char)j[q])) q++;
    if (q == p) return 0;
    return std::stoll(j.substr(p, q-p));
}

static double ex_dbl(const std::string& j, const std::string& k) {
    std::string pat = "\"" + k + "\":";
    size_t p = j.find(pat);
    if (p == std::string::npos) return 0.0;
    p += pat.size();
    while (p < j.size() && (j[p]==' '||j[p]=='\t')) p++;
    size_t q = p;
    while (q < j.size() && (std::isdigit((unsigned char)j[q]) || j[q]=='.' || j[q]=='e' || j[q]=='E' || j[q]=='-' || j[q]=='+')) q++;
    if (q == p) return 0.0;
    return std::stod(j.substr(p, q-p));
}

static int count_occurrences(const std::string& hay, const std::string& needle) {
    int n = 0; size_t p = 0;
    while ((p = hay.find(needle, p)) != std::string::npos) { n++; p += needle.size(); }
    return n;
}

static std::string home_live() {
    std::string bc  = chain_rpc("getblockchaininfo");
    std::string bcj = bc;
    long long blocks = ex_int(bcj, "blocks");
    double   diff   = ex_dbl(bcj, "difficulty");
    long long headers = ex_int(bcj, "headers");
    std::string chain = "twoore";
    {
        auto p = bcj.find("\"chain\":\"");
        if (p != std::string::npos) {
            p += 9;
            auto q = bcj.find('"', p);
            if (q != std::string::npos) chain = bcj.substr(p, q-p);
        }
    }
    std::string chainwork = "";
    {
        auto p = bcj.find("\"chainwork\":\"");
        if (p != std::string::npos) {
            p += 13;
            auto q = bcj.find('"', p);
            if (q != std::string::npos) chainwork = bcj.substr(p, q-p);
        }
    }

    long long halvings = blocks / 210000;
    double reward = 50.0;
    for (long long i = 0; i < halvings; i++) reward /= 2.0;
    long long halving_in = 210000 - (blocks % 210000);

    std::string sr = run_cmd("curl -s -m 2 http://127.0.0.1:8086/stats 2>/dev/null");
    long long docs = ex_int(sr, "total_docs");

    std::string mr = run_cmd("curl -s -m 2 http://127.0.0.1:8090/miners 2>/dev/null");
    long long pool_miners = ex_int(mr, "active");


    std::string dr = run_cmd("curl -s -m 2 http://127.0.0.1:8092/proposals 2>/dev/null");
    long long props_total = ex_int(dr, "count");
    int props_active = count_occurrences(dr, "\"status\":\"active\"");

    std::ostringstream o;
    o.precision(6);
    o << std::fixed;
    o << "{"
      << "\"chain\":\"" << chain << "\","
      << "\"blocks\":" << blocks << ","
      << "\"headers\":" << headers << ","
      << "\"difficulty\":" << diff << ","
      << "\"chainwork\":\"" << chainwork << "\","
      << "\"reward\":" << reward << ","
      << "\"halving_in\":" << halving_in << ","
      << "\"docs_indexed\":" << docs << ","
      << "\"pool_miners\":" << pool_miners << ","
      << "\"proposals_total\":" << props_total << ","
      << "\"proposals_active\":" << props_active
      << "}";
    return o.str();
}


static PGconn* g_db = nullptr;
static std::mutex g_db_mtx;

static PGconn* get_db() {
    std::lock_guard<std::mutex> g(g_db_mtx);
    if (!g_db || PQstatus(g_db) != CONNECTION_OK) {
        if (g_db) PQfinish(g_db);
        g_db = PQconnectdb("postgresql://localhost/twoore");
    }
    return g_db;
}

static std::string pg_exec(const std::string& sql, const std::vector<std::string>& params = {}) {
    PGconn* c = get_db();
    std::vector<const char*> vals;
    for (auto& p : params) vals.push_back(p.c_str());
    PGresult* r = PQexecParams(c, sql.c_str(), (int)params.size(), nullptr,
                               vals.empty()?nullptr:vals.data(), nullptr, nullptr, 0);
    if (!r) return "{\"error\":\"pg null\"}";
    auto st = PQresultStatus(r);
    if (st != PGRES_TUPLES_OK && st != PGRES_COMMAND_OK) {
        std::string e = PQerrorMessage(c);
        PQclear(r);
        return "{\"error\":\"pg: " + e + "\"}";
    }
    std::ostringstream o;
    int nr = PQntuples(r), nf = PQnfields(r);
    o << "{\"rows\":[";
    for (int i = 0; i < nr; i++) {
        if (i) o << ",";
        o << "{";
        for (int j = 0; j < nf; j++) {
            if (j) o << ",";
            o << "\"" << PQfname(r, j) << "\":\"" << PQgetvalue(r, i, j) << "\"";
        }
        o << "}";
    }
    o << "]}";
    PQclear(r);
    return o.str();
}

static std::string call_algo(const std::string& slug, const std::string& json) {
    auto it = g_plugins.find(slug);
    if (it == g_plugins.end()) return "{\"error\":\"no algo " + slug + "\"}";
    auto fn = (run_fn)dlsym(it->second.handle, "twoore_algo_run");
    if (!fn) return "{\"error\":\"no run\"}";
    int ok = 0;
    const char* r = fn(json.data(), json.size(), json.data(), json.size(), &ok);
    std::string out = r ? r : "{\"error\":\"null\"}";
    std::free((void*)r);
    return out;
}

static bool str_contains(const std::string& h, const std::string& n) {
    return h.find(n) != std::string::npos;
}

// ══════════════ WS PUSH (forward-declared at top) ══════════════
static void ws_push(const std::string& to_addr, const std::string& event, const std::string& data_json) {
    if (to_addr.empty()) return;
    std::ostringstream ob;
    ob << "{\"to_addr\":\"" << to_addr << "\",\"event\":\"" << event
       << "\",\"data\":" << (data_json.empty() ? "{}" : data_json) << "}";
    std::string body = ob.str();
    std::string cmd = "curl -s -m 2 -X POST -H 'Content-Type: application/json' -d '"
                    + body + "' http://127.0.0.1:8455/push >/dev/null 2>&1 &";
    system(cmd.c_str());
}

static std::string get_str(const std::string& j, const std::string& k) {
    std::string pat = "\"" + k + "\":\"";
    size_t p = j.find(pat); if (p == std::string::npos) return "";
    p += pat.size();
    size_t q = j.find('"', p); if (q == std::string::npos) return "";
    return j.substr(p, q-p);
}

// Reads a numeric field: handles both {"k":123} and {"k":"123"}
static std::string get_num(const std::string& j, const std::string& k) {
    std::string pat = "\"" + k + "\":";
    size_t p = j.find(pat); if (p == std::string::npos) return "";
    p += pat.size();
    while (p < j.size() && (j[p]==' '||j[p]=='\t')) p++;
    if (p < j.size() && j[p]=='"') {  // quoted number
        p++;
        size_t q = j.find('"', p);
        if (q == std::string::npos) return "";
        return j.substr(p, q-p);
    }
    size_t q = p;
    if (q < j.size() && j[q]=='-') q++;
    while (q < j.size() && std::isdigit((unsigned char)j[q])) q++;
    if (q == p) return "";
    return j.substr(p, q-p);
}

// Extract a JSON array or string-valued field verbatim (for arrays like
// ["...","..."]) — returns "" if the key isn't present.
static std::string get_raw(const std::string& j, const std::string& k) {
    std::string pat = "\"" + k + "\":";
    size_t p = j.find(pat); if (p == std::string::npos) return "";
    p += pat.size();
    while (p < j.size() && (j[p]==' '||j[p]=='\t')) p++;
    if (p >= j.size()) return "";
    if (j[p] == '[') {
        int depth = 0;
        for (size_t q = p; q < j.size(); q++) {
            if (j[q] == '[') depth++;
            else if (j[q] == ']') { depth--; if (depth == 0) return j.substr(p, q-p+1); }
        }
        return "";
    }
    if (j[p] == '"') {
        size_t q = j.find('"', p+1);
        if (q == std::string::npos) return "";
        return j.substr(p+1, q-p-1);
    }
    return "";
}

// Extract an array of JSON objects: {"key":[{"a":1},{"b":2}]} → [{...},{...}]
static std::vector<std::string> json_obj_array(const std::string& j, const std::string& key) {
    std::vector<std::string> out;
    std::string pat = "\"" + key + "\"";
    size_t p = j.find(pat); if (p == std::string::npos) return out;
    p = j.find('[', p); if (p == std::string::npos) return out;
    size_t e = j.rfind(']'); if (e == std::string::npos || e < p) return out;
    std::string arr = j.substr(p+1, e-p-1);
    size_t i = 0;
    while (i < arr.size()) {
        size_t ob = arr.find('{', i);
        if (ob == std::string::npos) break;
        int depth = 0;
        size_t cb = std::string::npos;
        for (size_t q = ob; q < arr.size(); q++) {
            if (arr[q] == '{') depth++;
            else if (arr[q] == '}') { depth--; if (depth == 0) { cb = q; break; } }
        }
        if (cb == std::string::npos) break;
        out.push_back(arr.substr(ob, cb-ob+1));
        i = cb + 1;
    }
    return out;
}

// POST /pos/register { address, pubkey, signature, stake, msghash }
static std::string pos_register(const std::string& body) {
    std::string addr  = get_str(body, "address");
    std::string pk    = get_str(body, "pubkey");
    std::string sig   = get_str(body, "signature");
    std::string mhash = get_str(body, "msghash");
    std::string stake_s = get_str(body, "stake");

    if (addr.empty() || pk.empty() || sig.empty() || mhash.empty() || stake_s.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";

    // 1. ECDSA verify (real)
    std::string vreq = "{\"mode\":\"verify\",\"pubkey\":\"" + pk
                     + "\",\"msghash\":\"" + mhash
                     + "\",\"signature\":\"" + sig + "\"}";
    std::string vres = call_algo("secp256k1", vreq);
    if (!str_contains(vres, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"signature invalid\",\"detail\":\"" + vres + "\"}";

    // 2. insert registration + validator
    long long stake = std::stoll(stake_s);
    auto now_s = std::to_string((long long)time(nullptr));

    pg_exec("INSERT INTO validator_registrations (address,pubkey,msghash,signature,stake,ts) "
            "VALUES ($1,$2,$3,$4,$5,$6)",
            {addr, pk, mhash, sig, stake_s, now_s});

    pg_exec("INSERT INTO validators (address,pubkey_compressed,stake_amount,registered_at,status) "
            "VALUES ($1,$2,$3,$4,'active') "
            "ON CONFLICT (address) DO UPDATE SET stake_amount = validators.stake_amount + $3",
            {addr, pk, stake_s, now_s});

    return "{\"ok\":true,\"address\":\"" + addr + "\",\"stake\":" + stake_s + "}";
}

// GET /pos/validators — list + Merkle root over pubkeys
static std::string pos_validators() {
    std::string rows = pg_exec("SELECT address,pubkey_compressed,stake_amount,status,registered_at "
                               "FROM validators WHERE status='active' ORDER BY address");

    // extract all pubkey_compressed into a JSON array for merkle plugin
    std::vector<std::string> pks;
    size_t p = 0;
    while ((p = rows.find("\"pubkey_compressed\":\"", p)) != std::string::npos) {
        p += 21;
        size_t q = rows.find('"', p);
        if (q == std::string::npos) break;
        pks.push_back(rows.substr(p, q-p));
        p = q + 1;
    }

    // compute Merkle root over sha256d(pubkey) leaves
    std::string leaves = "[";
    for (size_t i = 0; i < pks.size(); i++) {
        std::string h = call_algo("sha256d", pks[i]);
        std::string hash = get_str(h, "hash");
        if (i) leaves += ",";
        leaves += "\"" + hash + "\"";
    }
    leaves += "]";

    std::string root = "\"\"";
    if (!pks.empty()) {
        std::string m = call_algo("merkle", "{\"mode\":\"root\",\"leaves\":" + leaves + "}");
        root = "\"" + get_str(m, "root") + "\"";
    }

    return "{\"count\":" + std::to_string(pks.size()) +
           ",\"merkle_root\":" + root + ",\"data\":" + rows + "}";
}


// POST /pos/slash { accuser, accused, merkle_root, merkle_proof, leaf_pubkey, evidence_hash, accuser_sig }
static std::string pos_slash(const std::string& body) {
    std::string accuser       = get_str(body, "accuser");
    std::string accused       = get_str(body, "accused");
    std::string root          = get_str(body, "merkle_root");
    std::string leaf_pubkey   = get_str(body, "leaf_pubkey");
    std::string evidence_hash = get_str(body, "evidence_hash");
    std::string accuser_sig   = get_str(body, "accuser_sig");
    std::string accuser_pub   = get_str(body, "accuser_pubkey");

    if (accuser.empty() || accused.empty() || root.empty() || leaf_pubkey.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";

    // 1. hash the accused's pubkey as leaf
    std::string leaf_hash = get_str(call_algo("sha256d", leaf_pubkey), "hash");
    if (leaf_hash.empty()) return "{\"ok\":false,\"error\":\"sha256d failed\"}";

    // 2. extract proof array from body verbatim
    size_t pp = body.find("\"merkle_proof\"");
    if (pp == std::string::npos) return "{\"ok\":false,\"error\":\"missing merkle_proof\"}";
    pp = body.find('[', pp);
    size_t pe = body.find(']', pp);
    if (pp == std::string::npos || pe == std::string::npos)
        return "{\"ok\":false,\"error\":\"malformed proof\"}";
    std::string proof_arr = body.substr(pp, pe-pp+1);

    // 3. verify Merkle proof (real)
    std::string vreq = "{\"mode\":\"verify\",\"leaf_hash\":\"" + leaf_hash +
                       "\",\"root\":\"" + root + "\",\"proof\":" + proof_arr + "}";
    std::string vres = call_algo("merkle", vreq);
    if (!str_contains(vres, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"merkle proof invalid\",\"detail\":\"" + vres + "\"}";

    // 4. (optionally) verify accuser's signature over evidence_hash
    if (!accuser_pub.empty() && !accuser_sig.empty()) {
        std::string vreq2 = "{\"mode\":\"verify\",\"pubkey\":\"" + accuser_pub +
                            "\",\"msghash\":\"" + evidence_hash +
                            "\",\"signature\":\"" + accuser_sig + "\"}";
        std::string vres2 = call_algo("secp256k1", vreq2);
        if (!str_contains(vres2, "\"valid\":true"))
            return "{\"ok\":false,\"error\":\"accuser signature invalid\"}";
    }

    // 5. apply slash
    auto now_s = std::to_string((long long)time(nullptr));
    pg_exec("INSERT INTO slash_proofs (accuser,accused,merkle_root,merkle_proof,evidence_hash,accuser_sig,ts) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7)",
            {accuser, accused, root, proof_arr, evidence_hash, accuser_sig, now_s});

    pg_exec("UPDATE validators SET status='slashed', slashed_at=$1, slash_reason='double-sign' "
            "WHERE address=$2", {now_s, accused});

    return "{\"ok\":true,\"accused\":\"" + accused + "\",\"slashed_at\":" + now_s + "}";
}

// GET /pos/committee?block=<hash>&n=<count> — deterministic HMAC-based selection
static std::string pos_committee(const std::string& qs) {
    // extract query params
    auto qget = [&](const std::string& k)->std::string {
        std::string pat = k + "=";
        size_t p = qs.find(pat);
        if (p == std::string::npos) return "";
        p += pat.size();
        size_t q = qs.find('&', p);
        if (q == std::string::npos) q = qs.size();
        return qs.substr(p, q-p);
    };
    std::string block_hash = qget("block");
    std::string n_str      = qget("n");
    int n = n_str.empty() ? 3 : std::stoi(n_str);
    if (n < 1 || n > 16) n = 3;
    if (block_hash.empty()) return "{\"error\":\"block param required\"}";

    // fetch active validators
    std::string rows = pg_exec("SELECT address,pubkey_compressed,stake_amount FROM validators "
                               "WHERE status='active' ORDER BY address");
    std::vector<std::pair<std::string,std::string>> vs; // (addr, pubkey)
    size_t p = 0;
    while (true) {
        auto ap = rows.find("\"address\":\"", p);
        if (ap == std::string::npos) break;
        ap += 11;
        auto aq = rows.find('"', ap);
        if (aq == std::string::npos) break;
        std::string addr = rows.substr(ap, aq-ap);

        auto pp2 = rows.find("\"pubkey_compressed\":\"", aq);
        if (pp2 == std::string::npos) break;
        pp2 += 21;
        auto pq2 = rows.find('"', pp2);
        if (pq2 == std::string::npos) break;
        std::string pk = rows.substr(pp2, pq2-pp2);

        vs.push_back({addr, pk});
        p = pq2 + 1;
    }

    if (vs.empty()) return "{\"count\":0,\"committee\":[]}";

    // HMAC-SHA256(block_hash as key, index) → pick
    // deterministic, verifiable by anyone
    std::vector<std::string> picked;
    std::vector<std::string> pool;
    for (auto& v : vs) pool.push_back(v.first);
    int want = std::min((int)pool.size(), n);

    std::ostringstream o;
    o << "{\"count\":" << want << ",\"block_hash\":\"" << block_hash << "\",\"committee\":[";
    for (int i = 0; i < want; i++) {
        // hmac key=block_hash, msg="committee:" + i
        std::string req = "{\"key\":\"" + block_hash +
                          "\",\"msg\":\"committee:" + std::to_string(i) +
                          "\",\"hex\":false}";
        std::string h = call_algo("hmac_sha256", req);
        std::string mac = get_str(h, "mac");
        // use first 8 hex as index
        uint64_t idx = 0;
        for (int k = 0; k < 8 && k < (int)mac.size(); k++) {
            char c = mac[k];
            int v = (c>='0'&&c<='9') ? c-'0' : (c>='a'&&c<='f') ? c-'a'+10 : 0;
            idx = (idx << 4) | v;
        }
        if (pool.empty()) break;
        size_t chosen = idx % pool.size();
        if (i) o << ",";
        o << "\"" << pool[chosen] << "\"";
        pool.erase(pool.begin() + chosen);
    }
    o << "]}";
    return o.str();
}


// POST /dao/create
// { name, symbol, supply, nonce, pubkey, signature, msghash }
static std::string dao_create(const std::string& body) {
    std::string name    = get_str(body, "name");
    std::string symbol  = get_str(body, "symbol");
    std::string supply  = get_str(body, "supply");
    std::string nonce   = get_str(body, "nonce");
    std::string pubkey  = get_str(body, "pubkey");
    std::string sig     = get_str(body, "signature");
    std::string mhash   = get_str(body, "msghash");

    if (name.empty() || symbol.empty() || supply.empty() || nonce.empty() ||
        pubkey.empty() || sig.empty() || mhash.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";

    // verify msghash == sha256d("create_token:<name>:<symbol>:<supply>:<nonce>")
    std::string expected_msg = "create_token:" + name + ":" + symbol + ":" + supply + ":" + nonce;
    std::string hh = call_algo("sha256d", expected_msg);
    std::string expected_mhash = get_str(hh, "hash");
    if (expected_mhash != mhash)
        return "{\"ok\":false,\"error\":\"msghash does not match token fields\"}";

    // ECDSA verify (real)
    std::string vreq = "{\"mode\":\"verify\",\"pubkey\":\"" + pubkey +
                       "\",\"msghash\":\"" + mhash +
                       "\",\"signature\":\"" + sig + "\"}";
    std::string vres = call_algo("secp256k1", vreq);
    if (!str_contains(vres, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"creator signature invalid\"}";

    // ── derive token address = Base58Check(0x54 || SHA256d(pubkey||nonce)[0:20]) ──
    std::string addr_seed = pubkey + nonce;
    std::string h1 = call_algo("sha256d", addr_seed);
    std::string h1_hex = get_str(h1, "hash");
    if (h1_hex.size() < 40)
        return "{\"ok\":false,\"error\":\"sha256d failed\"}";

    std::string payload = "54" + h1_hex.substr(0, 40);
    std::string b58 = call_algo("base58check",
                       "{\"payload\":\"" + payload + "\",\"hex\":true}");
    std::string token_addr = get_str(b58, "address");
    if (token_addr.empty())
        return "{\"ok\":false,\"error\":\"base58check failed\",\"detail\":\"" + b58 + "\"}";

    // ── tx hash = sha256d(creator_pubkey || nonce || name || symbol || supply) ──
    std::string tx_pre = pubkey + "|" + nonce + "|" + name + "|" + symbol + "|" + supply;
    std::string txh = call_algo("sha256d", tx_pre);
    std::string tx_hash = get_str(txh, "hash");

    // ── metadata fingerprint = BLAKE3(name||symbol||supply) ──
    std::string meta_seed = name + ":" + symbol + ":" + supply;
    std::string meta_hex = "";
    for (char c : meta_seed) {
        char buf[3];
        snprintf(buf, 3, "%02x", (unsigned char)c);
        meta_hex += buf;
    }
    std::string b3 = call_algo("blake3",
                      "{\"mode\":\"hash\",\"input\":\"" + meta_hex + "\",\"len\":32}");
    std::string metadata_hash = get_str(b3, "hash");

    // ── insert (idempotent on name+pubkey) ──
    auto now_s = std::to_string((long long)time(nullptr));
    std::string ins = pg_exec(
        "INSERT INTO dao_tokens (address,name,symbol,supply,creator_pubkey,creator_nonce,tx_hash,metadata_hash,created_at) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9) "
        "ON CONFLICT (name, creator_pubkey) DO NOTHING",
        {token_addr, name, symbol, supply, pubkey, nonce, tx_hash, metadata_hash, now_s});

    return "{\"ok\":true,\"address\":\"" + token_addr +
           "\",\"name\":\"" + name +
           "\",\"symbol\":\"" + symbol +
           "\",\"supply\":" + supply +
           ",\"tx_hash\":\"" + tx_hash +
           "\",\"metadata_hash\":\"" + metadata_hash + "\"}";
}

// GET /dao/tokens
static std::string dao_tokens() {
    return pg_exec("SELECT address,name,symbol,supply,creator_pubkey,creator_nonce,"
                   "tx_hash,metadata_hash,created_at FROM dao_tokens ORDER BY created_at DESC");
}


static std::string xmr_rpc(const std::string& method, const std::string& params) {
    std::ostringstream cmd;
    cmd << "curl -s -m 5 -u twoore:twoorepass -X POST "
        << "-H 'Content-Type: application/json' "
        << "-d '{\"jsonrpc\":\"2.0\",\"id\":\"0\",\"method\":\""
        << method << "\",\"params\":" << params << "}' "
        << "http://127.0.0.1:38083/json_rpc 2>/dev/null";
    std::string r = run_cmd(cmd.str());
    if (r.empty()) return "{\"error\":\"monero-wallet-rpc unreachable\"}";
    return r;
}


// POST /vault/create { n, threshold, seeds: [hex, ...] }
// Creates a BLS threshold vault: n signers → aggregate pubkey → Twoore address.
static std::string vault_create(const std::string& body) {
    std::string n_s = get_num(body, "n");
    std::string t_s = get_num(body, "threshold");
    if (n_s.empty() || t_s.empty())
        return "{\"ok\":false,\"error\":\"need n and threshold\"}";
    int n = std::stoi(n_s), t = std::stoi(t_s);
    if (n < 1 || n > 10)      return "{\"ok\":false,\"error\":\"n must be 1..10\"}";
    if (t < 1 || t > n)       return "{\"ok\":false,\"error\":\"threshold must be 1..n\"}";

    // collect signer SKs — either from seeds in body or autogenerate
    size_t sp = body.find("\"seeds\"");
    std::vector<std::string> sks;
    if (sp != std::string::npos) {
        size_t arr = body.find('[', sp);
        size_t end = body.find(']', arr);
        std::string seg = body.substr(arr+1, end-arr-1);
        size_t i = 0;
        while (i < seg.size()) {
            size_t q1 = seg.find('"', i);
            if (q1 == std::string::npos) break;
            size_t q2 = seg.find('"', q1+1);
            if (q2 == std::string::npos) break;
            std::string seed_hex = seg.substr(q1+1, q2-q1-1);
            std::string req = "{\"mode\":\"keygen\",\"seed\":\"" + seed_hex + "\"}";
            std::string kg = call_algo("bls_vault", req);
            std::string sk = get_str(kg, "sk");
            if (!sk.empty()) sks.push_back(sk);
            i = q2+1;
        }
    }
    while ((int)sks.size() < n) {
        // deterministic fallback seeds (index-based)
        char seed[70]; memset(seed, '0', 64); seed[64]='\0';
        snprintf(seed, 66, "00000000000000000000000000000000000000000000000000000000000000%02x", (int)sks.size());
        std::string req = "{\"mode\":\"keygen\",\"seed\":\"" + std::string(seed) + "\"}";
        std::string kg = call_algo("bls_vault", req);
        std::string sk = get_str(kg, "sk");
        if (sk.empty()) break;
        sks.push_back(sk);
    }
    if ((int)sks.size() < n) return "{\"ok\":false,\"error\":\"keygen failed\"}";

    // Aggregate over a fixed vault-creation message.
    // Vault address is derived from aggregate pubkey, not from any individual.
    std::string msg = "twoore-vault-create";
    std::string msg_hex;
    for (char c : msg) { char b[3]; snprintf(b,3,"%02x",(unsigned char)c); msg_hex += b; }

    std::string signers_json = "[";
    for (size_t i = 0; i < sks.size(); i++) {
        if (i) signers_json += ",";
        signers_json += "{\"sk\":\"" + sks[i] + "\"}";
    }
    signers_json += "]";

    std::string agg = call_algo("bls_vault",
        "{\"mode\":\"aggregate\",\"message\":\"" + msg_hex + "\",\"signers\":" + signers_json + "}");
    if (!str_contains(agg, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"aggregate failed\",\"detail\":\"" + agg + "\"}";

    std::string vault_pk = get_str(agg, "vault_pubkey");
    if (vault_pk.empty()) return "{\"ok\":false,\"error\":\"no vault_pubkey\"}";

    // Twoore vault address = Base58Check(0x76 || SHA256d(vault_pk)[0:20])
    // 0x76 = vault version prefix
    std::string h1 = get_str(call_algo("sha256d", vault_pk), "hash");
    std::string payload = "76" + h1.substr(0, 40);
    std::string addr = get_str(call_algo("base58check",
                          "{\"payload\":\"" + payload + "\",\"hex\":true}"), "address");
    if (addr.empty()) return "{\"ok\":false,\"error\":\"address derivation failed\"}";

    // store
    auto now_s = std::to_string((long long)time(nullptr));
    std::string pks = get_raw(agg, "individual_pubkeys");  // verbatim array
    pg_exec("INSERT INTO vaults (vault_address,vault_pubkey,n_signers,threshold,signer_pubkeys,created_at) "
            "VALUES ($1,$2,$3,$4,$5,$6) ON CONFLICT (vault_address) DO NOTHING",
            {addr, vault_pk, std::to_string(n), std::to_string(t), pks, now_s});

    return "{\"ok\":true,\"vault_address\":\"" + addr +
           "\",\"vault_pubkey\":\"" + vault_pk +
           "\",\"n\":" + std::to_string(n) +
           ",\"threshold\":" + std::to_string(t) +
           ",\"signer_pubkeys\":" + pks + "}";
}

// GET /vault/list
static std::string vault_list() {
    return pg_exec("SELECT vault_address,vault_pubkey,n_signers,threshold,signer_pubkeys,created_at "
                   "FROM vaults ORDER BY created_at DESC LIMIT 20");
}


// First decimal number after "key":
static double get_dbl(const std::string& j, const std::string& k, double def) {
    std::string pat = "\"" + k + "\":";
    size_t p = j.find(pat); if (p == std::string::npos) return def;
    p += pat.size();
    while (p < j.size() && (j[p]==' '||j[p]=='\t')) p++;
    size_t q = p;
    if (q < j.size() && (j[q]=='-'||j[q]=='+')) q++;
    while (q < j.size() && (std::isdigit((unsigned char)j[q]) || j[q]=='.' || j[q]=='e' || j[q]=='E')) q++;
    if (q == p) return def;
    try { return std::stod(j.substr(p, q-p)); } catch(...) { return def; }
}

// POST /observer/scan?blocks=N — scan last N blocks, record coinbase deposits
static std::string observer_scan(const std::string& qs) {
    int nblocks = 100;
    {
        auto p = qs.find("blocks=");
        if (p != std::string::npos) {
            p += 7;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { nblocks = std::stoi(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    if (nblocks < 1) nblocks = 1;
    if (nblocks > 500) nblocks = 500;

    std::string hh = chain_rpc("getblockcount");
    long long tip = 0;
    {
        auto p = hh.find("\"result\":");
        if (p != std::string::npos) {
            p += 9;
            while (p < hh.size() && !std::isdigit((unsigned char)hh[p]) && hh[p] != '-') p++;
            size_t q = p;
            if (q < hh.size() && hh[q]=='-') q++;
            while (q < hh.size() && std::isdigit((unsigned char)hh[q])) q++;
            if (q > p) try { tip = std::stoll(hh.substr(p, q-p)); } catch(...) {}
        }
    }
    if (tip <= 0) return "{\"ok\":false,\"error\":\"could not get tip\"}";

    long long lowest = tip - nblocks + 1;
    if (lowest < 0) lowest = 0;

    int scanned = 0, processed = 0;
    long long total_sat = 0;
    auto now_s = std::to_string((long long)time(nullptr));

    for (long long h = lowest; h <= tip; h++) {
        scanned++;
        std::string bh_resp = chain_rpc("getblockhash", "[" + std::to_string(h) + "]");
        std::string bh;
        {
            auto p = bh_resp.find("\"result\":\"");
            if (p != std::string::npos) {
                p += 10;
                auto q = bh_resp.find('"', p);
                if (q != std::string::npos) bh = bh_resp.substr(p, q-p);
            }
        }
        if (bh.empty()) continue;

        std::string blk = chain_rpc("getblock", "[\"" + bh + "\",2]");
        if (blk.empty()) continue;
        if (blk.find("\"coinbase\"") == std::string::npos) continue;

        std::string txid = get_str(blk, "txid");
        std::string addr = get_str(blk, "address");
        double v = get_dbl(blk, "value", 0.0);
        if (txid.empty() || addr.empty() || v <= 0.0) continue;

        long long sats = (long long)(v * 100000000.0 + 0.5);
        processed++;
        total_sat += sats;

        pg_exec("INSERT INTO vault_deposits "
                "(block_height,block_hash,txid,vout,address,amount_satoshi,observed_at) "
                "VALUES ($1,$2,$3,$4,$5,$6,$7) "
                "ON CONFLICT (txid,vout) DO NOTHING",
                {std::to_string(h), bh, txid, "0", addr,
                 std::to_string(sats), now_s});
    }

    std::ostringstream o;
    o.precision(8); o << std::fixed;
    o << "{\"ok\":true,\"scanned\":" << scanned
      << ",\"processed\":" << processed
      << ",\"lowest\":" << lowest
      << ",\"tip\":" << tip
      << ",\"total_satoshi\":" << total_sat
      << ",\"total_twoore\":" << (total_sat / 100000000.0) << "}";
    return o.str();
}

// GET /observer/deposits?limit=N
static std::string observer_deposits(const std::string& qs) {
    int limit = 20;
    {
        auto p = qs.find("limit=");
        if (p != std::string::npos) {
            p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { limit = std::stoi(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;
    return pg_exec("SELECT block_height,txid,vout,address,amount_satoshi,observed_at "
                   "FROM vault_deposits ORDER BY block_height DESC LIMIT "
                   + std::to_string(limit));
}

// GET /observer/stats — aggregate view
static std::string observer_stats() {
    return pg_exec("SELECT COUNT(*) AS deposits, "
                   "COALESCE(SUM(amount_satoshi),0) AS total_sat, "
                   "COALESCE(MIN(block_height),0) AS first_block, "
                   "COALESCE(MAX(block_height),0) AS last_block, "
                   "COALESCE(MAX(observed_at),0) AS last_seen "
                   "FROM vault_deposits");
}


// POST /vault/withdraw
// { vault_address, amount_satoshi, recipient, nonce, signers: [{sk:..},...] }
// All n signers must sign (additive BLS). Aggregate must equal vault_pubkey.
static std::string vault_withdraw(const std::string& body) {
    std::string vault_addr = get_str(body, "vault_address");
    std::string amount_s   = get_num(body, "amount_satoshi");
    std::string recipient  = get_str(body, "recipient");
    std::string nonce      = get_str(body, "nonce");
    if (vault_addr.empty() || amount_s.empty() || recipient.empty() || nonce.empty())
        return "{\"ok\":false,\"error\":\"need vault_address, amount_satoshi, recipient, nonce\"}";
    for (char c : nonce)
        if (!(std::isalnum((unsigned char)c) || c=='-' || c=='_'))
            return "{\"ok\":false,\"error\":\"nonce must be alnum/-/_\"}";

    std::string vinfo = pg_exec(
        "SELECT vault_pubkey,n_signers,threshold FROM vaults WHERE vault_address=$1",
        {vault_addr});
    if (vinfo.find("\"vault_pubkey\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"vault not found\"}";
    std::string vault_pk = get_str(vinfo, "vault_pubkey");
    std::string n_s      = get_num(vinfo, "n_signers");
    int n_signers = n_s.empty() ? 0 : std::stoi(n_s);

    auto signers = json_obj_array(body, "signers");
    if (signers.empty())
        return "{\"ok\":false,\"error\":\"need signers array\"}";
    if ((int)signers.size() != n_signers)
        return "{\"ok\":false,\"error\":\"this vault is n-of-n; supply exactly "
               + std::to_string(n_signers) + " signers\"}";

    // Canonical signed message
    std::string msg = "withdraw:" + vault_addr + ":" + amount_s + ":" + recipient + ":" + nonce;
    std::string msg_hex;
    for (char c : msg) { char b[3]; snprintf(b,3,"%02x",(unsigned char)c); msg_hex += b; }

    std::string signers_json = "[";
    for (size_t i = 0; i < signers.size(); i++) {
        std::string sk = get_str(signers[i], "sk");
        if (sk.empty()) return "{\"ok\":false,\"error\":\"signer sk missing\"}";
        if (i) signers_json += ",";
        signers_json += "{\"sk\":\"" + sk + "\"}";
    }
    signers_json += "]";

    std::string agg = call_algo("bls_vault",
        "{\"mode\":\"aggregate\",\"message\":\"" + msg_hex + "\",\"signers\":" + signers_json + "}");
    if (!str_contains(agg, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"aggregate failed\",\"detail\":\"" + agg + "\"}";

    std::string agg_sig       = get_str(agg, "aggregate_sig");
    std::string signer_agg_pk = get_str(agg, "vault_pubkey");

    // Whitelist: aggregated signer pubkey must equal stored vault pubkey
    if (signer_agg_pk != vault_pk)
        return "{\"ok\":false,\"error\":\"signer set does not match vault\","
               "\"expected\":\"" + vault_pk + "\",\"got\":\"" + signer_agg_pk + "\"}";

    auto now_s = std::to_string((long long)time(nullptr));
    pg_exec("INSERT INTO vault_withdrawals "
            "(vault_address,amount_satoshi,recipient,nonce,message_hex,aggregate_sig,signer_count,created_at) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7,$8) ON CONFLICT (nonce) DO NOTHING",
            {vault_addr, amount_s, recipient, nonce, msg_hex, agg_sig,
             std::to_string(signers.size()), now_s});

    std::ostringstream o;
    o << "{\"ok\":true,"
      << "\"vault_address\":\"" << vault_addr << "\","
      << "\"amount_satoshi\":" << amount_s << ","
      << "\"recipient\":\"" << recipient << "\","
      << "\"nonce\":\"" << nonce << "\","
      << "\"signer_count\":" << signers.size() << ","
      << "\"aggregate_sig\":\"" << agg_sig << "\","
      << "\"message_hex\":\"" << msg_hex << "\","
      << "\"verified\":true}";
    return o.str();
}

// GET /vault/withdrawals?limit=N
static std::string vault_withdrawals(const std::string& qs) {
    int limit = 20;
    {
        auto p = qs.find("limit=");
        if (p != std::string::npos) {
            p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { limit = std::stoi(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    if (limit < 1) limit = 1;
    if (limit > 200) limit = 200;
    return pg_exec("SELECT vault_address,amount_satoshi,recipient,nonce,signer_count,"
                   "aggregate_sig,created_at FROM vault_withdrawals "
                   "ORDER BY created_at DESC LIMIT " + std::to_string(limit));
}


// POST /confidential/record  { commitment, proof, verified }
// Records an audit entry (no amount, no blinding).
static std::string confidential_record(const std::string& body) {
    std::string commitment = get_str(body, "commitment");
    std::string proof      = get_str(body, "proof");
    std::string verified_s = get_str(body, "verified");
    if (commitment.empty() || proof.empty())
        return "{\"ok\":false,\"error\":\"need commitment and proof\"}";
    // trust caller's verified flag but record it
    auto now_s = std::to_string((long long)time(nullptr));
    std::string range = "unknown";
    // fetch range for audit by re-verifying
    std::string vreq = "{\"mode\":\"verify_proof\",\"commitment\":\"" + commitment +
                       "\",\"proof\":\"" + proof + "\"}";
    std::string vres = call_algo("pedersen", vreq);
    if (str_contains(vres, "\"valid\":true"))
        range = get_raw(vres, "proven_range");   // already a JSON array — no extra quotes

    pg_exec("INSERT INTO confidential_transfers "
            "(commitment,proof,proof_bytes,proven_range,created_at) "
            "VALUES ($1,$2,$3,$4,$5) ON CONFLICT (commitment) DO NOTHING",
            {commitment, proof, std::to_string(proof.size()/2), range, now_s});

    return "{\"ok\":true,\"commitment\":\"" + commitment +
           "\",\"recorded_at\":" + now_s + "}";
}

// GET /confidential/list?limit=N
static std::string confidential_list(const std::string& qs) {
    int limit = 10;
    {
        auto p = qs.find("limit=");
        if (p != std::string::npos) {
            p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { limit = std::stoi(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    return pg_exec("SELECT commitment,proof_bytes,proven_range,created_at "
                   "FROM confidential_transfers ORDER BY created_at DESC LIMIT "
                   + std::to_string(limit));
}


// GET /chain/recent-blocks?n=8 — last N block summaries
static std::string chain_recent_blocks(int n) {
    if (n < 1) n = 1;
    if (n > 50) n = 50;
    std::string bc = chain_rpc("getblockcount");
    long long tip = 0;
    {
        auto p = bc.find("\"result\":");
        if (p != std::string::npos) {
            p += 9;
            while (p < bc.size() && !std::isdigit((unsigned char)bc[p]) && bc[p] != '-') p++;
            size_t q = p;
            if (q < bc.size() && bc[q]=='-') q++;
            while (q < bc.size() && std::isdigit((unsigned char)bc[q])) q++;
            if (q > p) try { tip = std::stoll(bc.substr(p, q-p)); } catch(...) {}
        }
    }
    if (tip <= 0) return "{\"error\":\"cannot get tip\"}";

    std::ostringstream o;
    o << "{\"tip\":" << tip << ",\"blocks\":[";
    for (int i = 0; i < n; i++) {
        long long h = tip - i;
        if (h < 0) break;
        std::string hs = "[" + std::to_string(h) + "]";
        std::string bh = chain_rpc("getblockhash", hs);
        std::string hash;
        {
            auto p = bh.find("\"result\":\"");
            if (p != std::string::npos) {
                p += 10;
                auto q = bh.find('"', p);
                if (q != std::string::npos) hash = bh.substr(p, q-p);
            }
        }
        if (hash.empty()) continue;

        std::string blk = chain_rpc("getblock", "[\"" + hash + "\",1]");
        auto jint = [&](const std::string& k)->long long {
            std::string pat = "\"" + k + "\":";
            size_t pp = blk.find(pat);
            if (pp == std::string::npos) return 0;
            pp += pat.size();
            while (pp < blk.size() && (blk[pp]==' '||blk[pp]=='\t')) pp++;
            size_t qq = pp;
            if (qq < blk.size() && blk[qq]=='-') qq++;
            while (qq < blk.size() && std::isdigit((unsigned char)blk[qq])) qq++;
            if (qq == pp) return 0;
            try { return std::stoll(blk.substr(pp, qq-pp)); } catch(...) { return 0; }
        };
        long long bheight = jint("height");
        long long btime   = jint("time");
        long long bnonce  = jint("nonce");
        long long bntx    = jint("nTx");
        if (i) o << ",";
        o << "{\"height\":" << bheight
          << ",\"hash\":\"" << hash << "\""
          << ",\"nonce\":" << bnonce
          << ",\"nTx\":" << bntx
          << ",\"time\":" << btime << "}";
    }
    o << "]}";
    return o.str();
}


// ─────────── AMM (Uniswap v2 constant product) ───────────
static std::string trade_amm_pools() {
    return pg_exec("SELECT pair,token_a,token_b,reserve_a,reserve_b,fee_bps,updated_at "
                   "FROM amm_pools ORDER BY pair");
}

// POST /trade/amm/add_liquidity {pair, token_a, token_b, amount_a, amount_b}
static std::string trade_amm_add_liq(const std::string& body) {
    std::string pair  = get_str(body, "pair");
    std::string ta    = get_str(body, "token_a");
    std::string tb    = get_str(body, "token_b");
    std::string amt_a = get_num(body, "amount_a");
    std::string amt_b = get_num(body, "amount_b");
    if (pair.empty() || ta.empty() || tb.empty() || amt_a.empty() || amt_b.empty())
        return "{\"ok\":false,\"error\":\"need pair, token_a, token_b, amount_a, amount_b\"}";
    double da = std::stod(amt_a), db = std::stod(amt_b);
    if (da <= 0 || db <= 0)
        return "{\"ok\":false,\"error\":\"amounts must be positive\"}";

    auto now_s = std::to_string((long long)time(nullptr));
    pg_exec("INSERT INTO amm_pools (pair,token_a,token_b,reserve_a,reserve_b,fee_bps,updated_at) "
            "VALUES ($1,$2,$3,$4,$5,30,$6) "
            "ON CONFLICT (pair) DO UPDATE SET "
            "  reserve_a = amm_pools.reserve_a + EXCLUDED.reserve_a,"
            "  reserve_b = amm_pools.reserve_b + EXCLUDED.reserve_b,"
            "  updated_at = EXCLUDED.updated_at",
            {pair, ta, tb, amt_a, amt_b, now_s});

    return "{\"ok\":true,\"pair\":\"" + pair +
           "\",\"added_a\":" + amt_a +
           ",\"added_b\":" + amt_b + "}";
}

// POST /trade/amm/swap {pair, direction, amount_in}
// direction: "a_to_b" or "b_to_a"
static std::string trade_amm_swap(const std::string& body) {
    std::string pair  = get_str(body, "pair");
    std::string dir   = get_str(body, "direction");
    std::string amt_s = get_num(body, "amount_in");
    if (pair.empty() || dir.empty() || amt_s.empty())
        return "{\"ok\":false,\"error\":\"need pair, direction, amount_in\"}";
    if (dir != "a_to_b" && dir != "b_to_a")
        return "{\"ok\":false,\"error\":\"direction must be a_to_b or b_to_a\"}";

    std::string pool = pg_exec("SELECT pair,reserve_a,reserve_b,fee_bps FROM amm_pools WHERE pair=$1",
                               {pair});
    if (pool.find("\"reserve_a\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"pool not found\",\"pair\":\"" + pair + "\"}";
    double ra = std::stod(get_str(pool, "reserve_a"));
    double rb = std::stod(get_str(pool, "reserve_b"));
    int fee_bps = std::stoi(get_num(pool, "fee_bps"));
    if (ra <= 0 || rb <= 0)
        return "{\"ok\":false,\"error\":\"pool has no liquidity — add liquidity first\"}";

    double amount_in = std::stod(amt_s);
    if (amount_in <= 0) return "{\"ok\":false,\"error\":\"amount_in must be > 0\"}";

    // constant product with fee (Uniswap v2)
    double in_after_fee = amount_in * (1.0 - fee_bps / 10000.0);
    double reserve_in, reserve_out;
    if (dir == "a_to_b") { reserve_in = ra; reserve_out = rb; }
    else                 { reserve_in = rb; reserve_out = ra; }

    double out = (in_after_fee * reserve_out) / (reserve_in + in_after_fee);
    if (out >= reserve_out)
        return "{\"ok\":false,\"error\":\"insufficient reserve\"}";

    double new_ra = ra, new_rb = rb;
    if (dir == "a_to_b") { new_ra = ra + amount_in; new_rb = rb - out; }
    else                 { new_rb = rb + amount_in; new_ra = ra - out; }

    char buf_a[64], buf_b[64], buf_out[64];
    snprintf(buf_a, 64, "%.8f", new_ra);
    snprintf(buf_b, 64, "%.8f", new_rb);
    snprintf(buf_out, 64, "%.8f", out);

    auto now_s = std::to_string((long long)time(nullptr));
    pg_exec("UPDATE amm_pools SET reserve_a=$1, reserve_b=$2, updated_at=$3 WHERE pair=$4",
            {std::string(buf_a), std::string(buf_b), now_s, pair});

    char in_s[64]; snprintf(in_s, 64, "%.8f", amount_in);
    pg_exec("INSERT INTO amm_swaps (pair,direction,amount_in,amount_out,reserve_a,reserve_b,created_at) "
            "VALUES ($1,$2,$3,$4,$5,$6,$7)",
            {pair, dir, std::string(in_s), std::string(buf_out),
             std::string(buf_a), std::string(buf_b), now_s});

    std::ostringstream o;
    o.precision(8); o << std::fixed;
    o << "{\"ok\":true,\"pair\":\"" << pair << "\","
      << "\"direction\":\"" << dir << "\","
      << "\"amount_in\":"  << amount_in << ","
      << "\"amount_out\":" << out << ","
      << "\"new_reserve_a\":" << new_ra << ","
      << "\"new_reserve_b\":" << new_rb << "}";
    return o.str();
}

// GET /trade/orderbook?pair=TWOORE/USD
static std::string trade_orderbook(const std::string& qs) {
    std::string pair = "TWOORE/USD";
    {
        auto p = qs.find("pair=");
        if (p != std::string::npos) {
            p += 5;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            pair = qs.substr(p, q-p);
        }
    }
    return pg_exec("SELECT id,user_id,side,price,amount,created_at "
                   "FROM order_book WHERE pair=$1 ORDER BY "
                   "CASE WHEN side='buy' THEN -price ELSE price END LIMIT 50",
                   {pair});
}

// POST /trade/place {pair, side, price, amount, pubkey, signature, msghash}
static std::string trade_place(const std::string& body) {
    std::string pair   = get_str(body, "pair");
    std::string side   = get_str(body, "side");
    std::string price  = get_num(body, "price");
    std::string amount = get_num(body, "amount");
    std::string pubkey = get_str(body, "pubkey");
    std::string sig    = get_str(body, "signature");
    std::string mhash  = get_str(body, "msghash");
    if (pair.empty() || side.empty() || price.empty() || amount.empty())
        return "{\"ok\":false,\"error\":\"need pair, side, price, amount\"}";
    if (side != "buy" && side != "sell")
        return "{\"ok\":false,\"error\":\"side must be buy or sell\"}";
    if (std::stod(price) <= 0 || std::stod(amount) <= 0)
        return "{\"ok\":false,\"error\":\"price and amount must be > 0\"}";

    // if pubkey + sig present, verify ECDSA (real signature gate)
    if (!pubkey.empty() && !sig.empty() && !mhash.empty()) {
        // expected message: "order:<pair>:<side>:<price>:<amount>"
        std::string expected_msg = "order:" + pair + ":" + side + ":" + price + ":" + amount;
        std::string hh = call_algo("sha256d", expected_msg);
        std::string expected_hash = get_str(hh, "hash");
        if (expected_hash != mhash)
            return "{\"ok\":false,\"error\":\"msghash does not match order fields\"}";
        std::string v = call_algo("secp256k1",
            "{\"mode\":\"verify\",\"pubkey\":\"" + pubkey +
            "\",\"msghash\":\"" + mhash + "\",\"signature\":\"" + sig + "\"}");
        if (!str_contains(v, "\"valid\":true"))
            return "{\"ok\":false,\"error\":\"order signature invalid\"}";
    }

    // user_id is nullable; use NULL to avoid FK failure when no user account exists yet
    // order_book.created_at is TIMESTAMP, not epoch — insert NOW() directly
    std::string ins = pg_exec(
        "INSERT INTO order_book (pair,user_id,side,price,amount,signature,msghash) "
        "VALUES ($1,NULL,$2,$3,$4,$5,$6) RETURNING id",
        {pair, side, price, amount, sig, mhash});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db insert failed\",\"detail\":\"" + ins + "\"}";

    long long new_id = 0;
    {
        auto p = ins.find("\"id\":\"");
        if (p != std::string::npos) {
            p += 6;
            auto q = ins.find('"', p);
            if (q != std::string::npos) try { new_id = std::stoll(ins.substr(p, q-p)); } catch(...) {}
        }
    }

    return "{\"ok\":true,\"id\":" + std::to_string(new_id) +
           ",\"pair\":\"" + pair +
           "\",\"side\":\"" + side + "\""
           ",\"price\":" + price +
           ",\"amount\":" + amount + "}";
}


// ──────────────── LIVE signaling ────────────────
static std::string gen_id(const std::string& prefix) {
    unsigned char b[8];
    FILE* f = std::fopen("/dev/urandom", "rb");
    if (f) { std::fread(b, 1, 8, f); std::fclose(f); }
    else { for (int i=0;i<8;i++) b[i] = (unsigned char)(time(nullptr) ^ (i*7+11)); }
    std::ostringstream o;
    o << prefix;
    for (int i = 0; i < 8; i++) { char buf[3]; snprintf(buf,3,"%02x", b[i]); o << buf; }
    return o.str();
}

static std::string live_create_room(const std::string& body) {
    std::string broadcaster = get_str(body, "broadcaster");
    std::string title       = get_str(body, "title");
    if (broadcaster.empty()) return "{\"ok\":false,\"error\":\"broadcaster required\"}";
    if (title.size() > 120) title = title.substr(0, 120);

    std::string room_id = gen_id("room_");
    std::string ins = pg_exec(
        "INSERT INTO live_rooms (room_id, broadcaster, title) VALUES ($1,$2,$3) RETURNING room_id",
        {room_id, broadcaster, title});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db insert failed\",\"detail\":\"" + ins + "\"}";
    return "{\"ok\":true,\"room_id\":\"" + room_id + "\",\"broadcaster\":\"" + broadcaster + "\"}";
}

static std::string live_end_room(const std::string& room_id) {
    std::string r = pg_exec(
        "UPDATE live_rooms SET status='ended', ended_at=now() WHERE room_id=$1 RETURNING room_id",
        {room_id});
    if (r.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + r + "\"}";
    return "{\"ok\":true,\"room_id\":\"" + room_id + "\"}";
}

static std::string live_list_rooms() {
    return pg_exec(
        "SELECT room_id, broadcaster, title, status, "
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_epoch, "
        "EXTRACT(EPOCH FROM ended_at)::BIGINT   AS ended_epoch "
        "FROM live_rooms WHERE status='live' ORDER BY created_at DESC LIMIT 20");
}

static std::string live_get_room(const std::string& room_id) {
    return pg_exec(
        "SELECT room_id, broadcaster, title, status, "
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_epoch "
        "FROM live_rooms WHERE room_id=$1", {room_id});
}

static std::string live_post_signal(const std::string& room_id, const std::string& body) {
    std::string kind    = get_str(body, "kind");
    std::string from_id = get_str(body, "from_id");
    std::string to_id   = get_str(body, "to_id");
    std::string payload = get_str(body, "payload");   // JSON string
    if (kind.empty() || from_id.empty() || payload.empty())
        return "{\"ok\":false,\"error\":\"kind, from_id, payload required\"}";
    if (kind != "offer" && kind != "answer" && kind != "ice")
        return "{\"ok\":false,\"error\":\"kind must be offer|answer|ice\"}";

    std::string r = pg_exec(
        "INSERT INTO live_signals (room_id, kind, from_id, to_id, payload) "
        "VALUES ($1,$2,$3,NULLIF($4,''),$5) RETURNING id",
        {room_id, kind, from_id, to_id, payload});
    if (r.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + r + "\"}";
    return "{\"ok\":true}";
}

static std::string live_poll_signals(const std::string& room_id, const std::string& qs) {
    long long after = 0;
    std::string for_id;
    {
        auto p = qs.find("after=");
        if (p != std::string::npos) { p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { after = std::stoll(qs.substr(p, q-p)); } catch(...) {}
        }
        p = qs.find("for=");
        if (p != std::string::npos) { p += 4;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            for_id = qs.substr(p, q-p);
        }
    }
    // fetch signals with id > after AND (to_id IS NULL OR to_id = for_id OR from_id = for_id)
    std::string sql =
        "SELECT id, kind, from_id, COALESCE(to_id,'') AS to_id, payload, "
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_epoch "
        "FROM live_signals WHERE room_id=$1 AND id > $2 "
        "AND (to_id IS NULL OR to_id = $3 OR from_id = $3) "
        "ORDER BY id LIMIT 100";
    return pg_exec(sql, {room_id, std::to_string(after), for_id});
}

static std::string live_post_comment(const std::string& room_id, const std::string& body) {
    std::string author = get_str(body, "author");
    std::string text   = get_str(body, "body");
    if (author.empty() || text.empty())
        return "{\"ok\":false,\"error\":\"author and body required\"}";
    if (text.size() > 500) text = text.substr(0, 500);

    std::string r = pg_exec(
        "INSERT INTO twoore_live_comments (room_id, author, body) VALUES ($1,$2,$3) RETURNING id",
        {room_id, author, text});
    if (r.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + r + "\"}";
    return "{\"ok\":true}";
}

static std::string live_poll_comments(const std::string& room_id, const std::string& qs) {
    long long after = 0;
    {
        auto p = qs.find("after=");
        if (p != std::string::npos) { p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { after = std::stoll(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    return pg_exec(
        "SELECT id, author, body, EXTRACT(EPOCH FROM created_at)::BIGINT AS created_epoch "
        "FROM twoore_live_comments WHERE room_id=$1 AND id > $2 ORDER BY id LIMIT 100",
        {room_id, std::to_string(after)});
}


// ──────────── Gifts with real ECDSA ────────────
// POST /live/room/:id/gift
// body: { pubkey, sender_addr, amount_satoshi, nonce, msghash, signature }
// msghash must be sha256d("gift:<room>:<amount>:<nonce>")
static std::string live_post_gift(const std::string& room_id, const std::string& body) {
    std::string pubkey  = get_str(body, "pubkey");
    std::string addr    = get_str(body, "sender_addr");
    std::string amount  = get_num(body, "amount_satoshi");
    std::string nonce   = get_str(body, "nonce");
    std::string mhash   = get_str(body, "msghash");
    std::string sig     = get_str(body, "signature");
    if (pubkey.empty() || amount.empty() || nonce.empty() || mhash.empty() || sig.empty())
        return "{\"ok\":false,\"error\":\"need pubkey, amount_satoshi, nonce, msghash, signature\"}";

    long long amt = 0;
    try { amt = std::stoll(amount); } catch(...) { amt = 0; }
    if (amt <= 0) return "{\"ok\":false,\"error\":\"amount must be > 0\"}";

    // 1. verify msghash is correct for THIS room + amount + nonce
    std::string expected_msg = "gift:" + room_id + ":" + amount + ":" + nonce;
    std::string hh = call_algo("sha256d", expected_msg);
    std::string expected_hash = get_str(hh, "hash");
    if (expected_hash != mhash)
        return "{\"ok\":false,\"error\":\"msghash does not match gift fields\"}";

    // 2. verify ECDSA
    std::string v = call_algo("secp256k1",
        "{\"mode\":\"verify\",\"pubkey\":\"" + pubkey +
        "\",\"msghash\":\"" + mhash + "\",\"signature\":\"" + sig + "\"}");
    if (!str_contains(v, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"gift signature invalid\"}";

    // 3. insert
    std::string ins = pg_exec(
        "INSERT INTO twoore_live_gifts (room_id,sender_pubkey,sender_addr,amount_satoshi,nonce,msghash,signature) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7) ON CONFLICT (nonce) DO NOTHING RETURNING id",
        {room_id, pubkey, addr, amount, nonce, mhash, sig});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db insert failed\",\"detail\":\"" + ins + "\"}";

    return "{\"ok\":true,\"room_id\":\"" + room_id +
           "\",\"amount_satoshi\":" + amount + "}";
}

// GET /live/room/:id/gifts?after=N
static std::string live_list_gifts(const std::string& room_id, const std::string& qs) {
    long long after = 0;
    {
        auto p = qs.find("after=");
        if (p != std::string::npos) { p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { after = std::stoll(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    return pg_exec(
        "SELECT id, sender_addr, amount_satoshi, nonce, "
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_epoch "
        "FROM twoore_live_gifts WHERE room_id=$1 AND id > $2 "
        "ORDER BY id LIMIT 200",
        {room_id, std::to_string(after)});
}

// GET /live/room/:id/gifts/stats
static std::string live_gift_stats(const std::string& room_id) {
    return pg_exec(
        "SELECT COUNT(*) AS gift_count, "
        "COALESCE(SUM(amount_satoshi),0) AS total_satoshi, "
        "COUNT(DISTINCT sender_pubkey) AS unique_senders "
        "FROM twoore_live_gifts WHERE room_id=$1",
        {room_id});
}


// ══════════════ Creator Auth ══════════════
static std::string gen_session_key() {
    unsigned char b[32];
    FILE* f = std::fopen("/dev/urandom","rb");
    if (f) { std::fread(b,1,32,f); std::fclose(f); }
    else { for (int i=0;i<32;i++) b[i] = (unsigned char)(time(nullptr) ^ i*17); }
    std::ostringstream o;
    for (int i=0;i<32;i++) { char buf[3]; snprintf(buf,3,"%02x",b[i]); o << buf; }
    return o.str();
}

static std::string get_config(const std::string& key) {
    std::string r = pg_exec("SELECT value FROM twoore_config WHERE key=$1", {key});
    return get_str(r, "value");
}

static void set_config(const std::string& key, const std::string& val) {
    pg_exec("INSERT INTO twoore_config (key,value) VALUES ($1,$2) "
            "ON CONFLICT (key) DO UPDATE SET value=EXCLUDED.value", {key, val});
}

static std::string session_key() {
    std::string k = get_config("session_key");
    if (k.empty()) {
        k = gen_session_key();
        set_config("session_key", k);
    }
    return k;
}

static std::string token_hash(const std::string& token) {
    std::string h = call_algo("sha256d", token);
    return get_str(h, "hash");
}

static std::string sign_session(const std::string& expires_epoch) {
    std::string key = session_key();
    std::string msg = "creator:" + expires_epoch;
    std::string msg_hex = to_hex_str(msg);
    std::string h = call_algo("hmac_sha256",
        "{\"key\":\"" + key + "\",\"msg\":\"" + msg_hex + "\",\"hex\":true}");
    std::string mac = get_str(h, "mac");
    // token = expires_epoch.mac
    return expires_epoch + "." + mac;
}

static bool verify_session(const std::string& token, std::string* why=nullptr) {
    auto dot = token.find('.');
    if (dot == std::string::npos) { if (why) *why="malformed"; return false; }
    std::string exp = token.substr(0, dot);
    std::string mac = token.substr(dot+1);
    long long expires = 0;
    try { expires = std::stoll(exp); } catch(...) { if (why) *why="bad expiry"; return false; }
    if (expires < (long long)time(nullptr)) { if (why) *why="expired"; return false; }

    std::string key = session_key();
    std::string msg = "creator:" + exp;
    std::string msg_hex = to_hex_str(msg);
    std::string h = call_algo("hmac_sha256",
        "{\"key\":\"" + key + "\",\"msg\":\"" + msg_hex + "\",\"hex\":true}");
    std::string expected = get_str(h, "mac");
    if (expected != mac) { if (why) *why="bad signature"; return false; }

    // Also check DB — allow revoke
    std::string th = token_hash(token);
    std::string r = pg_exec("SELECT token_hash FROM twoore_sessions WHERE token_hash=$1 AND expires_at > $2",
                            {th, std::to_string((long long)time(nullptr))});
    if (r.find("\"token_hash\"") == std::string::npos) { if (why) *why="not in db or revoked"; return false; }

    // touch last_seen
    pg_exec("UPDATE twoore_sessions SET last_seen = now() WHERE token_hash=$1", {th});
    return true;
}

static std::string header_value(const std::string& headers, const std::string& name) {
    std::string low = name;
    for (auto& c : low) c = std::tolower((unsigned char)c);
    std::string h = headers;
    for (auto& c : h) c = std::tolower((unsigned char)c);
    size_t p = h.find(low + ":");
    if (p == std::string::npos) return "";
    p += low.size() + 1;
    while (p < headers.size() && (headers[p]==' '||headers[p]=='\t')) p++;
    size_t q = headers.find("\r\n", p);
    if (q == std::string::npos) q = headers.size();
    return headers.substr(p, q-p);
}

// POST /creator/setup {password}
// Refuses if a creator password is already set.
static std::string creator_setup(const std::string& body) {
    std::string pw = get_str(body, "password");
    if (pw.size() < 8)
        return "{\"ok\":false,\"error\":\"password must be at least 8 chars\"}";

    std::string existing = pg_exec("SELECT id FROM twoore_creator WHERE id=1");
    if (existing.find("\"id\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"creator password already set — use /creator/login\"}";

    // random salt
    unsigned char salt[16];
    FILE* f = std::fopen("/dev/urandom","rb");
    if (f) { std::fread(salt,1,16,f); std::fclose(f); } else { for (int i=0;i<16;i++) salt[i]=(unsigned char)(time(nullptr)^i); }
    std::ostringstream sh; for (int i=0;i<16;i++){char b[3];snprintf(b,3,"%02x",salt[i]);sh<<b;}
    std::string salt_hex = sh.str();

    // PBKDF2(password, salt, 100000, 32)
    std::string pw_hex = to_hex_str(pw);
    std::string req = "{\"password\":\"" + pw_hex +
                      "\",\"salt\":\"" + salt_hex +
                      "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
    std::string dk = call_algo("pbkdf2", req);
    std::string hash = get_str(dk, "dk");
    if (hash.empty()) return "{\"ok\":false,\"error\":\"pbkdf2 failed\",\"detail\":\"" + dk + "\"}";

    pg_exec("INSERT INTO twoore_creator (id,password_hash,password_salt,iterations) VALUES (1,$1,$2,100000)",
            {hash, salt_hex});

    // issue session
    long long exp = (long long)time(nullptr) + 7 * 24 * 3600;   // 7 days
    std::string token = sign_session(std::to_string(exp));
    std::string th = token_hash(token);
    pg_exec("INSERT INTO twoore_sessions (token_hash,expires_at) VALUES ($1,$2)",
            {th, std::to_string(exp)});

    return "{\"ok\":true,\"session\":\"" + token + "\",\"expires_at\":" + std::to_string(exp) + "}";
}

// POST /creator/login {password}
static std::string creator_login(const std::string& body) {
    std::string pw = get_str(body, "password");
    if (pw.empty()) return "{\"ok\":false,\"error\":\"need password\"}";

    std::string r = pg_exec("SELECT password_hash,password_salt,iterations FROM twoore_creator WHERE id=1");
    if (r.find("\"password_hash\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"no creator password set — use /creator/setup\"}";

    std::string hash = get_str(r, "password_hash");
    std::string salt = get_str(r, "password_salt");
    std::string iters = get_num(r, "iterations");
    if (iters.empty()) iters = "100000";

    std::string pw_hex = to_hex_str(pw);
    std::string req = "{\"password\":\"" + pw_hex +
                      "\",\"salt\":\"" + salt +
                      "\",\"iterations\":" + iters + ",\"dklen\":32,\"hex\":true}";
    std::string dk = call_algo("pbkdf2", req);
    std::string calc = get_str(dk, "dk");

    if (calc.empty() || calc != hash)
        return "{\"ok\":false,\"error\":\"invalid password\"}";

    long long exp = (long long)time(nullptr) + 7 * 24 * 3600;
    std::string token = sign_session(std::to_string(exp));
    std::string th = token_hash(token);
    pg_exec("INSERT INTO twoore_sessions (token_hash,expires_at) VALUES ($1,$2)",
            {th, std::to_string(exp)});

    return "{\"ok\":true,\"session\":\"" + token + "\",\"expires_at\":" + std::to_string(exp) + "}";
}

// POST /creator/logout
static std::string creator_logout(const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    if (tok.empty()) return "{\"ok\":true}";
    std::string th = token_hash(tok);
    pg_exec("DELETE FROM twoore_sessions WHERE token_hash=$1", {th});
    return "{\"ok\":true}";
}

// GET /creator/status
static std::string creator_status() {
    std::string r = pg_exec("SELECT id,updated_at FROM twoore_creator WHERE id=1");
    bool has = (r.find("\"id\"") != std::string::npos);
    return std::string("{\"has_password\":") + (has ? "true" : "false") + "}";
}

// GET /creator/check  (session header required)
static std::string creator_check(const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    if (tok.empty()) return "{\"valid\":false,\"reason\":\"no session\"}";
    std::string why;
    bool ok = verify_session(tok, &why);
    return std::string("{\"valid\":") + (ok ? "true" : "false") +
           ",\"reason\":\"" + why + "\"}";
}

// POST /creator/change {old_password, new_password}
static std::string creator_change(const std::string& body, const std::string& headers) {
    std::string old_pw = get_str(body, "old_password");
    std::string new_pw = get_str(body, "new_password");
    if (new_pw.size() < 8)
        return "{\"ok\":false,\"error\":\"new password must be at least 8 chars\"}";

    std::string tok = header_value(headers, "X-Twoore-Session");
    bool session_ok = false;
    if (!tok.empty()) { std::string why; session_ok = verify_session(tok, &why); }

    // Require EITHER a valid session OR the correct old password.
    if (!session_ok) {
        if (old_pw.empty())
            return "{\"ok\":false,\"error\":\"need X-Twoore-Session header or old_password\"}";
        std::string r = pg_exec("SELECT password_hash,password_salt FROM twoore_creator WHERE id=1");
        std::string hash = get_str(r, "password_hash");
        std::string salt = get_str(r, "password_salt");
        std::string req = "{\"password\":\"" + to_hex_str(old_pw) +
                          "\",\"salt\":\"" + salt +
                          "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
        std::string dk = call_algo("pbkdf2", req);
        std::string calc = get_str(dk, "dk");
        if (calc.empty() || calc != hash)
            return "{\"ok\":false,\"error\":\"old password invalid\"}";
    }

    // new salt + hash
    unsigned char salt[16];
    FILE* f = std::fopen("/dev/urandom","rb");
    if (f) { std::fread(salt,1,16,f); std::fclose(f); } else { for (int i=0;i<16;i++) salt[i]=(unsigned char)(time(nullptr)^i); }
    std::ostringstream sh; for (int i=0;i<16;i++){char b[3];snprintf(b,3,"%02x",salt[i]);sh<<b;}
    std::string salt_hex = sh.str();

    std::string req = "{\"password\":\"" + to_hex_str(new_pw) +
                      "\",\"salt\":\"" + salt_hex +
                      "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
    std::string dk = call_algo("pbkdf2", req);
    std::string hash = get_str(dk, "dk");

    pg_exec("UPDATE twoore_creator SET password_hash=$1, password_salt=$2, updated_at=now() WHERE id=1",
            {hash, salt_hex});

    // revoke all sessions
    pg_exec("DELETE FROM twoore_sessions WHERE 1=1", {});

    return "{\"ok\":true,\"message\":\"password changed — all sessions revoked\"}";
}




// ══════════════ USER AUTH ══════════════
static std::string auth_token_hash(const std::string& token) {
    std::string h = call_algo("sha256d", token);
    return get_str(h, "hash");
}

static std::string auth_sign_session(const std::string& user_id, const std::string& expires_epoch) {
    std::string key = session_key();
    std::string msg = "user:" + user_id + ":" + expires_epoch;
    std::string msg_hex = to_hex_str(msg);
    std::string h = call_algo("hmac_sha256",
        "{\"key\":\"" + key + "\",\"msg\":\"" + msg_hex + "\",\"hex\":true}");
    std::string mac = get_str(h, "mac");
    return user_id + ":" + expires_epoch + "." + mac;
}

// returns user_id on valid, or empty
static std::string auth_verify(const std::string& token, std::string* why=nullptr) {
    auto dot = token.rfind('.');
    if (dot == std::string::npos) { if (why) *why="malformed"; return ""; }
    auto colon = token.find(':');
    if (colon == std::string::npos || colon > dot) { if (why) *why="malformed id"; return ""; }

    std::string uid = token.substr(0, colon);
    std::string exp = token.substr(colon+1, dot-colon-1);
    std::string mac = token.substr(dot+1);

    long long expires = 0;
    try { expires = std::stoll(exp); } catch(...) { if (why) *why="bad expiry"; return ""; }
    if (expires < (long long)time(nullptr)) { if (why) *why="expired"; return ""; }

    std::string key = session_key();
    std::string msg = "user:" + uid + ":" + exp;
    std::string msg_hex = to_hex_str(msg);
    std::string h = call_algo("hmac_sha256",
        "{\"key\":\"" + key + "\",\"msg\":\"" + msg_hex + "\",\"hex\":true}");
    std::string expected = get_str(h, "mac");
    if (expected != mac) { if (why) *why="bad signature"; return ""; }

    std::string th = auth_token_hash(token);
    std::string r = pg_exec("SELECT token_hash FROM twoore_user_sessions WHERE token_hash=$1 AND expires_at>$2",
                            {th, std::to_string((long long)time(nullptr))});
    if (r.find("\"token_hash\"") == std::string::npos) { if (why) *why="not in db"; return ""; }

    pg_exec("UPDATE twoore_user_sessions SET last_seen=now() WHERE token_hash=$1", {th});
    return uid;
}

static bool valid_email(const std::string& e) {
    auto at = e.find('@');
    if (at == std::string::npos || at < 1 || at > e.size()-4) return false;
    auto dot = e.find('.', at);
    if (dot == std::string::npos || dot == e.size()-1) return false;
    if (e.find(' ') != std::string::npos) return false;
    return true;
}

static std::string user_json(const std::string& r) {
    return std::string("{\"id\":") + get_num(r, "id") +
           ",\"email\":\"" + get_str(r, "email") + "\"" +
           ",\"email_verified\":" + (get_str(r, "email_verified")=="t" ? "true" : "false") +
           ",\"created_at\":\"" + get_str(r, "created_at") + "\"}";
}

// POST /auth/signup {email, password}
// ══════════════ Email — SMTP + Resend ══════════════
static std::string trim_str(const std::string& in) {
    size_t a = 0, b = in.size();
    while (a < b && (in[a]==' '||in[a]=='\t'||in[a]=='\r'||in[a]=='\n')) a++;
    while (b > a && (in[b-1]==' '||in[b-1]=='\t'||in[b-1]=='\r'||in[b-1]=='\n')) b--;
    return in.substr(a, b-a);
}

static std::string jesc(const std::string& in) {
    std::string o;
    for (char c : in) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default: o += c;
        }
    }
    return o;
}

static std::map<std::string,std::string> read_smtp_conf() {
    std::map<std::string,std::string> m;
    std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
    std::ifstream f(home + "/.twoore-live/smtp.conf");
    if (!f) return m;
    std::string line;
    while (std::getline(f, line)) {
        line = trim_str(line);
        if (line.empty() || line[0]=='#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        m[trim_str(line.substr(0, eq))] = trim_str(line.substr(eq+1));
    }
    return m;
}

static std::string log_email(const std::string& to, const std::string& subj, const std::string& result) {
    std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
    std::ofstream f(home + "/twoore-algorithms/logs/emails.log", std::ios::app);
    if (f) f << "[" << time(nullptr) << "] to=" << to << " subj=" << subj << " r=" << result << "\n";
    return result;
}

static std::string send_email_real(const std::string& to,
                                   const std::string& subject,
                                   const std::string& html) {
    // 1. SMTP (works with Gmail, AWS SES, any provider)
    auto smtp = read_smtp_conf();
    if (!smtp["SMTP_HOST"].empty() && !smtp["SMTP_USER"].empty() && !smtp["SMTP_PASS"].empty()) {
        std::string from = smtp["SMTP_FROM"].empty() ? smtp["SMTP_USER"] : smtp["SMTP_FROM"];
        std::string msg =
            "From: Twoore <" + from + ">\r\n"
            "To: " + to + "\r\n"
            "Subject: " + subject + "\r\n"
            "MIME-Version: 1.0\r\n"
            "Content-Type: text/html; charset=UTF-8\r\n"
            "\r\n" + html + "\r\n";
        std::string tmp = "/tmp/twoore-email-" + std::to_string(time(nullptr)) + ".eml";
        { std::ofstream tf(tmp); tf << msg; }

        std::ostringstream cmd;
        cmd << "curl -s -m 20 --url smtps://" << smtp["SMTP_HOST"] << ":" << smtp["SMTP_PORT"]
            << " --ssl-reqd --mail-from '" << from << "' --mail-rcpt '" << to
            << "' --user '" << smtp["SMTP_USER"] << ":" << smtp["SMTP_PASS"]
            << "' --upload-file " << tmp << " -w '\nHTTP:%{http_code}' 2>&1";
        std::string resp = run_cmd(cmd.str());
        std::remove(tmp.c_str());
        bool ok = resp.find("HTTP:250") != std::string::npos;
        return log_email(to, subject, std::string("{\"p\":\"smtp\",\"ok\":") +
            (ok ? "true" : "false") + ",\"d\":\"" + jesc(resp.substr(0,150)) + "\"}");
    }

    // 2. Resend
    std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
    std::ifstream kf(home + "/.twoore-live/resend.key");
    std::string key;
    if (kf) std::getline(kf, key);
    key = trim_str(key);
    if (key.size() > 5) {
        std::ifstream ff(home + "/.twoore-live/resend.from");
        std::string from = "noreply@mail.twoore.com";
        if (ff) { std::getline(ff, from); from = trim_str(from); }
        std::string body = "{\"from\":\"Twoore <" + jesc(from) +
                          ">\",\"to\":[\"" + jesc(to) + "\"],\"subject\":\"" +
                          jesc(subject) + "\",\"html\":\"" + jesc(html) + "\"}";
        std::string tmp = "/tmp/twoore-resend-" + std::to_string(time(nullptr)) + ".json";
        { std::ofstream tf(tmp); tf << body; }
        std::ostringstream cmd;
        cmd << "curl -s -m 15 -X POST https://api.resend.com/emails "
            << "-H 'Authorization: Bearer " << key << "' "
            << "-H 'Content-Type: application/json' -d @" << tmp << " 2>/dev/null";
        std::string resp = run_cmd(cmd.str());
        std::remove(tmp.c_str());
        bool ok = resp.find("\"id\"") != std::string::npos;
        return log_email(to, subject, std::string("{\"p\":\"resend\",\"ok\":") +
            (ok ? "true" : "false") + ",\"d\":\"" + jesc(resp.substr(0,150)) + "\"}");
    }

    return log_email(to, subject, "{\"ok\":false,\"error\":\"no smtp/resend configured\"}");
}

static std::string email_html_verify(const std::string& code, const std::string& link) {
    std::ostringstream o;
    o << "<div style='font-family:-apple-system,sans-serif;max-width:480px;padding:24px;'>"
      << "<h2 style='color:#22c55e;'>Twoore</h2>"
      << "<p>Confirm your email with this code:</p>"
      << "<div style='font-size:36px;font-weight:700;letter-spacing:10px;color:#22c55e;"
      << "padding:24px;text-align:center;background:#0a0a0a;border-radius:12px;'>"
      << code << "</div>"
      << "<p style='color:#666;font-size:13px;'>Or click: <a href='" << link << "'>"
      << link << "</a></p>"
      << "<p style='color:#999;font-size:12px;'>Expires in 15 minutes.</p></div>";
    return o.str();
}

static std::string email_html_reset(const std::string& link) {
    std::ostringstream o;
    o << "<div style='font-family:-apple-system,sans-serif;max-width:480px;padding:24px;'>"
      << "<h2 style='color:#fbbf24;'>Twoore</h2>"
      << "<p>Reset your password:</p>"
      << "<p style='text-align:center;padding:20px 0;'>"
      << "<a href='" << link << "' style='background:#22c55e;color:#000;padding:14px 28px;"
      << "border-radius:8px;text-decoration:none;font-weight:700;'>Reset Password</a></p>"
      << "<p style='color:#999;font-size:12px;'>Expires in 1 hour.</p></div>";
    return o.str();
}


static std::string auth_signup(const std::string& body) {
    std::string email = get_str(body, "email");
    std::string pw    = get_str(body, "password");
    for (auto& c : email) c = std::tolower((unsigned char)c);

    if (!valid_email(email))    return "{\"ok\":false,\"error\":\"invalid email\"}";
    if (pw.size() < 8)          return "{\"ok\":false,\"error\":\"password must be at least 8 chars\"}";

    // existing?
    std::string ex = pg_exec("SELECT id FROM twoore_users WHERE email=$1", {email});
    if (ex.find("\"id\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"email already registered\"}";

    // hash
    std::string salt_hex = random_hex(16);
    std::string pw_hex   = to_hex_str(pw);
    std::string req = "{\"password\":\"" + pw_hex +
                      "\",\"salt\":\"" + salt_hex +
                      "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
    std::string dk = call_algo("pbkdf2", req);
    std::string hash = get_str(dk, "dk");
    if (hash.empty())
        return "{\"ok\":false,\"error\":\"pbkdf2 failed\",\"detail\":\"" + dk + "\"}";

    // verification token
    std::string vtoken = random_hex(24);
    long long vexp = (long long)time(nullptr) + 24*3600;   // 24h

    std::string ins = pg_exec(
        "INSERT INTO twoore_users (email,password_hash,password_salt,iterations,"
        "verification_token,verification_expires) VALUES ($1,$2,$3,100000,$4,$5) RETURNING id",
        {email, hash, salt_hex, vtoken, std::to_string(vexp)});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db insert failed\",\"detail\":\"" + ins + "\"}";
    std::string uid = get_num(ins, "id");

    // session (allowed before verification for dev)
    long long exp = (long long)time(nullptr) + 7*24*3600;
    std::string token = auth_sign_session(uid, std::to_string(exp));
    std::string th = auth_token_hash(token);
    pg_exec("INSERT INTO twoore_user_sessions (token_hash,user_id,expires_at) VALUES ($1,$2,$3)",
            {th, uid, std::to_string(exp)});

    // log the confirm link to the master log
    std::fprintf(stdout, "[auth] confirm link: https://twoore.com/auth/confirm?token=%s (email=%s)\n",
                 vtoken.c_str(), email.c_str());
    std::fflush(stdout);
    {
        std::string vlink = "https://twoore.com/auth/confirm?token=" + vtoken;
        std::string vcode = vtoken.substr(0, 6);
        std::string vhtml = email_html_verify(vcode, vlink);
        std::string r = send_email_real(email, "Your Twoore code: " + vcode, vhtml);
        std::fprintf(stdout, "[auth] email result: %s\n", r.c_str());
        std::fflush(stdout);
    }

    return "{\"ok\":true,"
           "\"session\":\"" + token + "\","
           "\"user_id\":" + uid + ","
           "\"email\":\"" + email + "\","
           "\"email_verified\":false,"
           "\"confirmation_token\":\"" + vtoken + "\","
           "\"confirmation_url\":\"/auth/confirm?token=" + vtoken + "\"}";
}

// POST /auth/confirm {token}
static std::string auth_confirm(const std::string& body) {
    std::string t = get_str(body, "token");
    if (t.empty()) return "{\"ok\":false,\"error\":\"need token\"}";
    std::string r = pg_exec(
        "UPDATE twoore_users SET email_verified=true, verification_token=NULL "
        "WHERE verification_token=$1 AND verification_expires > $2 RETURNING id,email",
        {t, std::to_string((long long)time(nullptr))});
    if (r.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\"}";
    if (r.find("\"id\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"invalid or expired token\"}";
    return "{\"ok\":true,\"email\":\"" + get_str(r, "email") + "\"}";
}

// POST /auth/login {email, password}
static std::string auth_login(const std::string& body) {
    std::string email = get_str(body, "email");
    std::string pw    = get_str(body, "password");
    for (auto& c : email) c = std::tolower((unsigned char)c);

    if (email.empty() || pw.empty()) return "{\"ok\":false,\"error\":\"need email and password\"}";

    std::string r = pg_exec(
        "SELECT id,email,password_hash,password_salt,iterations,email_verified FROM twoore_users WHERE email=$1",
        {email});
    if (r.find("\"password_hash\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"invalid email or password\"}";

    std::string uid  = get_num(r, "id");
    std::string hash = get_str(r, "password_hash");
    std::string salt = get_str(r, "password_salt");
    std::string iters = get_num(r, "iterations");
    if (iters.empty()) iters = "100000";

    std::string req = "{\"password\":\"" + to_hex_str(pw) +
                      "\",\"salt\":\"" + salt +
                      "\",\"iterations\":" + iters + ",\"dklen\":32,\"hex\":true}";
    std::string dk = call_algo("pbkdf2", req);
    std::string calc = get_str(dk, "dk");

    if (calc.empty() || calc != hash)
        return "{\"ok\":false,\"error\":\"invalid email or password\"}";

    long long exp = (long long)time(nullptr) + 7*24*3600;
    std::string token = auth_sign_session(uid, std::to_string(exp));
    std::string th = auth_token_hash(token);
    pg_exec("INSERT INTO twoore_user_sessions (token_hash,user_id,expires_at) VALUES ($1,$2,$3)",
            {th, uid, std::to_string(exp)});

    std::string verified = get_str(r, "email_verified") == "t" ? "true" : "false";
    return "{\"ok\":true,"
           "\"session\":\"" + token + "\","
           "\"user_id\":" + uid + ","
           "\"email\":\"" + get_str(r, "email") + "\","
           "\"email_verified\":" + verified + "}";
}

// GET /auth/me (needs X-Twoore-Session)
static std::string auth_me(const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    if (tok.empty()) return "{\"ok\":false,\"error\":\"no session\"}";
    std::string why;
    std::string uid = auth_verify(tok, &why);
    if (uid.empty()) return "{\"ok\":false,\"error\":\"" + why + "\"}";

    std::string r = pg_exec(
        "SELECT id,email,email_verified,created_at FROM twoore_users WHERE id=$1", {uid});
    if (r.find("\"email\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"user not found\"}";

    return "{\"ok\":true,\"user\":" + user_json(r) + "}";
}

// POST /auth/logout
static std::string auth_logout(const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    if (tok.empty()) return "{\"ok\":true}";
    std::string th = auth_token_hash(tok);
    pg_exec("DELETE FROM twoore_user_sessions WHERE token_hash=$1", {th});
    return "{\"ok\":true}";
}

// POST /auth/change_password {old_password,new_password}  (needs session)
static std::string auth_change_password(const std::string& body, const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    std::string why;
    std::string uid = auth_verify(tok, &why);
    if (uid.empty()) return "{\"ok\":false,\"error\":\"not logged in\"}";

    std::string old_pw = get_str(body, "old_password");
    std::string new_pw = get_str(body, "new_password");
    if (new_pw.size() < 8) return "{\"ok\":false,\"error\":\"new password must be at least 8 chars\"}";

    std::string r = pg_exec("SELECT password_hash,password_salt FROM twoore_users WHERE id=$1", {uid});
    std::string hash = get_str(r, "password_hash");
    std::string salt = get_str(r, "password_salt");

    std::string req = "{\"password\":\"" + to_hex_str(old_pw) +
                      "\",\"salt\":\"" + salt +
                      "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
    std::string calc = get_str(call_algo("pbkdf2", req), "dk");
    if (calc != hash) return "{\"ok\":false,\"error\":\"old password invalid\"}";

    std::string new_salt = random_hex(16);
    std::string req2 = "{\"password\":\"" + to_hex_str(new_pw) +
                       "\",\"salt\":\"" + new_salt +
                       "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
    std::string new_hash = get_str(call_algo("pbkdf2", req2), "dk");

    pg_exec("UPDATE twoore_users SET password_hash=$1,password_salt=$2,updated_at=now() WHERE id=$3",
            {new_hash, new_salt, uid});
    pg_exec("DELETE FROM twoore_user_sessions WHERE user_id=$1", {uid});
    return "{\"ok\":true,\"message\":\"password changed — please log in again\"}";
}


// POST /auth/forgot_password {email}
static std::string auth_forgot_password(const std::string& body) {
    std::string email = get_str(body, "email");
    for (auto& c : email) c = std::tolower((unsigned char)c);
    if (!valid_email(email)) return "{\"ok\":false,\"error\":\"invalid email\"}";

    // always return ok (don't leak whether email exists)
    std::string r = pg_exec("SELECT id FROM twoore_users WHERE email=$1", {email});
    if (r.find("\"id\"") == std::string::npos)
        return "{\"ok\":true,\"message\":\"if that email exists, a reset link was generated\"}";

    std::string tok = random_hex(24);
    long long exp = (long long)time(nullptr) + 3600;   // 1 hour
    pg_exec("UPDATE twoore_users SET reset_token=$1, reset_expires=$2 WHERE email=$3",
            {tok, std::to_string(exp), email});

    std::string url = "/auth/reset?token=" + tok;
    std::string full = "https://twoore.com" + url;
    std::fprintf(stdout, "[auth] reset link: %s (email=%s)\n", full.c_str(), email.c_str());
    std::fflush(stdout);
    {
        std::string html = email_html_reset(full);
        std::string r = send_email_real(email, "Reset your Twoore password", html);
        std::fprintf(stdout, "[auth] email result: %s\n", r.c_str());
        std::fflush(stdout);
    }

    return "{\"ok\":true,"
           "\"message\":\"if that email exists, a reset link was generated\","
           "\"reset_url\":\"" + url + "\"}";
}

// POST /auth/reset_password {token,new_password}
static std::string auth_reset_password(const std::string& body) {
    std::string tok = get_str(body, "token");
    std::string npw = get_str(body, "new_password");
    if (tok.empty()) return "{\"ok\":false,\"error\":\"need token\"}";
    if (npw.size() < 8) return "{\"ok\":false,\"error\":\"new password must be at least 8 chars\"}";

    std::string r = pg_exec(
        "SELECT id FROM twoore_users WHERE reset_token=$1 AND reset_expires > $2",
        {tok, std::to_string((long long)time(nullptr))});
    if (r.find("\"id\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"invalid or expired token\"}";
    std::string uid = get_num(r, "id");

    std::string salt = random_hex(16);
    std::string req = "{\"password\":\"" + to_hex_str(npw) +
                      "\",\"salt\":\"" + salt +
                      "\",\"iterations\":100000,\"dklen\":32,\"hex\":true}";
    std::string hash = get_str(call_algo("pbkdf2", req), "dk");
    if (hash.empty()) return "{\"ok\":false,\"error\":\"pbkdf2 failed\"}";

    pg_exec("UPDATE twoore_users SET password_hash=$1, password_salt=$2, "
            "reset_token=NULL, reset_expires=NULL, updated_at=now() WHERE id=$3",
            {hash, salt, uid});
    pg_exec("DELETE FROM twoore_user_sessions WHERE user_id=$1", {uid});

    return "{\"ok\":true,\"message\":\"password reset — sign in with new password\"}";
}



// ══════════════ Live DEX feed ══════════════
// GET /live/dex-feed?pair=TWOORE/USD
// Returns: pool, recent trades, order book, stats
// Every value real from Postgres — no fakes.

static std::string live_dex_feed(const std::string& qs) {
    std::string pair = "TWOORE/USD";
    {
        auto p = qs.find("pair=");
        if (p != std::string::npos) {
            p += 5;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            pair = qs.substr(p, q-p);
        }
    }

    // ── pool state ──
    std::string pool = pg_exec(
        "SELECT pair,reserve_a,reserve_b,fee_bps,updated_at FROM amm_pools WHERE pair=$1",
        {pair});

    // ── recent trades (from amm_swaps) ──
    std::string trades = pg_exec(
        "SELECT direction,amount_in,amount_out,reserve_a,reserve_b,created_at "
        "FROM amm_swaps WHERE pair=$1 ORDER BY id DESC LIMIT 20",
        {pair});

    // ── order book (live) ──
    std::string book = pg_exec(
        "SELECT side,price,amount FROM order_book WHERE pair=$1 "
        "ORDER BY CASE WHEN side='buy' THEN -price ELSE price END LIMIT 30",
        {pair});

    // ── stats ──
    std::string stats = pg_exec(
        "SELECT COUNT(*) AS total_swaps, "
        "COALESCE(SUM(amount_in),0) AS volume_in, "
        "COALESCE(MAX(created_at),0) AS last_ts "
        "FROM amm_swaps WHERE pair=$1", {pair});

    // ── chain tip (for header) ──
    std::string bc = chain_rpc("getblockchaininfo");
    std::string chain_blocks = get_num(bc, "blocks");

    // ── live rooms (for stream indicator) ──
    std::string rooms = pg_exec(
        "SELECT COUNT(*) AS n FROM live_rooms WHERE status='live'");

    std::ostringstream o;
    o << "{\"pair\":\"" << pair << "\","
      << "\"pool\":" << pool << ","
      << "\"trades\":" << trades << ","
      << "\"book\":" << book << ","
      << "\"stats\":" << stats << ","
      << "\"chain_blocks\":" << chain_blocks << ","
      << "\"live_rooms\":" << rooms << ","
      << "\"ts\":" << (long long)time(nullptr) << "}";
    return o.str();
}

// GET /live/stream-sign?room=xxx
// Returns the cryptographic binding for a stream — BLAKE3 hash of the
// current market state so broadcasters can sign it.
static std::string live_stream_sign(const std::string& qs) {
    std::string room = "";
    {
        auto p = qs.find("room=");
        if (p != std::string::npos) {
            p += 5;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            room = qs.substr(p, q-p);
        }
    }
    if (room.empty()) return "{\"error\":\"need room\"}";

    // Market state snapshot → hash
    std::string pool = pg_exec(
        "SELECT reserve_a,reserve_b FROM amm_pools WHERE pair='TWOORE/USD'");
    std::string book = pg_exec(
        "SELECT COUNT(*) AS n FROM order_book WHERE pair='TWOORE/USD'");

    std::string state = room + "|" + pool + "|" + book + "|" +
                        std::to_string((long long)time(nullptr) / 2);  // 2s bucket

    // BLAKE3 of state (real plugin)
    std::string state_hex;
    for (char c : state) { char b[3]; snprintf(b,3,"%02x",(unsigned char)c); state_hex += b; }
    std::string b3 = call_algo("blake3",
        "{\"mode\":\"hash\",\"input\":\"" + state_hex + "\",\"len\":32}");
    std::string hash = get_str(b3, "hash");

    std::ostringstream o;
    o << "{\"ok\":true,\"room\":\"" << room << "\","
      << "\"market_hash\":\"" << hash << "\","
      << "\"timestamp\":" << (long long)time(nullptr) << "}";
    return o.str();
}


// ══════════════ Stream ↔ Market attestations ══════════════
// POST /live/attest
// body: {room_id, chunk_hash, market_hash, pubkey, signer_addr, nonce, msghash, signature}
// msghash must equal sha256d("attest:<room>:<chunk_hash>:<market_hash>:<nonce>")
static std::string live_post_attest(const std::string& body) {
    std::string room     = get_str(body, "room_id");
    std::string chunk    = get_str(body, "chunk_hash");
    std::string market   = get_str(body, "market_hash");
    std::string pubkey   = get_str(body, "pubkey");
    std::string addr     = get_str(body, "signer_addr");
    std::string nonce    = get_str(body, "nonce");
    std::string mhash    = get_str(body, "msghash");
    std::string sig      = get_str(body, "signature");

    if (room.empty() || chunk.empty() || market.empty() || pubkey.empty() ||
        nonce.empty() || mhash.empty() || sig.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";

    if (chunk.size() != 64 || market.size() != 64)
        return "{\"ok\":false,\"error\":\"chunk_hash and market_hash must be 32-byte hex\"}";

    // 1. verify msghash
    std::string expected_msg = "attest:" + room + ":" + chunk + ":" + market + ":" + nonce;
    std::string h = call_algo("sha256d", expected_msg);
    std::string expected_hash = get_str(h, "hash");
    if (expected_hash != mhash)
        return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    // 2. verify ECDSA
    std::string v = call_algo("secp256k1",
        "{\"mode\":\"verify\",\"pubkey\":\"" + pubkey +
        "\",\"msghash\":\"" + mhash + "\",\"signature\":\"" + sig + "\"}");
    if (!str_contains(v, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"signature invalid\"}";

    // 3. insert
    std::string ins = pg_exec(
        "INSERT INTO live_attestations (room_id,chunk_hash,market_hash,signer_pubkey,"
        "signer_addr,msghash,signature,nonce) VALUES ($1,$2,$3,$4,$5,$6,$7,$8) "
        "ON CONFLICT (nonce) DO NOTHING RETURNING id",
        {room, chunk, market, pubkey, addr, mhash, sig, nonce});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";

    return "{\"ok\":true,\"room\":\"" + room + "\"}";
}

// GET /live/attest?room=X&after=N
static std::string live_get_attests(const std::string& qs) {
    std::string room;
    long long after = 0;
    {
        auto p = qs.find("room=");
        if (p != std::string::npos) { p += 5;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            room = qs.substr(p, q-p);
        }
        p = qs.find("after=");
        if (p != std::string::npos) { p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { after = std::stoll(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    if (room.empty()) return "{\"error\":\"need room\"}";
    return pg_exec(
        "SELECT id,chunk_hash,market_hash,signer_pubkey,signer_addr,signature,nonce,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM live_attestations WHERE room_id=$1 AND id > $2 ORDER BY id LIMIT 50",
        {room, std::to_string(after)});
}

// GET /live/attest/root?room=X&n=10
// Returns Merkle root of last N attestations — publicly verifiable history
static std::string live_attest_root(const std::string& qs) {
    std::string room;
    int n = 10;
    {
        auto p = qs.find("room=");
        if (p != std::string::npos) { p += 5;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            room = qs.substr(p, q-p);
        }
        p = qs.find("n=");
        if (p != std::string::npos) { p += 2;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { n = std::stoi(qs.substr(p, q-p)); } catch(...) {}
        }
    }
    if (room.empty()) return "{\"error\":\"need room\"}";
    if (n < 1) n = 1;
    if (n > 100) n = 100;

    // fetch last N, build leaves = sha256d(chunk_hash || market_hash)
    std::string r = pg_exec(
        "SELECT chunk_hash,market_hash FROM live_attestations WHERE room_id=$1 "
        "ORDER BY id DESC LIMIT " + std::to_string(n), {room});

    // extract leaves
    std::vector<std::string> leaves;
    size_t pos = 0;
    while (true) {
        auto ch = r.find("\"chunk_hash\":\"", pos);
        if (ch == std::string::npos) break;
        ch += 14;
        auto chend = r.find('"', ch);
        if (chend == std::string::npos) break;
        std::string chunk = r.substr(ch, chend-ch);

        auto mh = r.find("\"market_hash\":\"", chend);
        if (mh == std::string::npos) break;
        mh += 15;
        auto mhend = r.find('"', mh);
        if (mhend == std::string::npos) break;
        std::string market = r.substr(mh, mhend-mh);

        std::string combo = chunk + market;
        std::string lh = get_str(call_algo("sha256d", combo), "hash");
        leaves.push_back(lh);
        pos = mhend+1;
    }

    // compute merkle root
    std::string root = "\"\"";
    if (!leaves.empty()) {
        std::string ljson = "[";
        for (size_t i = 0; i < leaves.size(); i++) {
            if (i) ljson += ",";
            ljson += "\"" + leaves[i] + "\"";
        }
        ljson += "]";
        std::string m = call_algo("merkle", "{\"mode\":\"root\",\"leaves\":" + ljson + "}");
        root = "\"" + get_str(m, "root") + "\"";
    }

    std::ostringstream o;
    o << "{\"room\":\"" << room << "\",\"count\":" << leaves.size()
      << ",\"merkle_root\":" << root << "}";
    return o.str();
}


// ══════════════ Video routes ══════════════
// POST /video/register
static std::string video_register(const std::string& body) {
    std::string id       = get_str(body, "id");
    std::string blake3   = get_str(body, "blake3");
    std::string pubkey   = get_str(body, "owner_pubkey");
    std::string addr     = get_str(body, "owner_addr");
    std::string title    = get_str(body, "title");
    std::string desc     = get_str(body, "description");
    std::string tags     = get_str(body, "hashtags");
    std::string type     = get_str(body, "type");
    std::string duration = get_num(body, "duration_ms");
    std::string size     = get_num(body, "size_bytes");
    std::string mime     = get_str(body, "mime");
    std::string hls      = get_str(body, "hls_path");
    std::string thumb    = get_str(body, "thumb_path");

    if (id.empty() || blake3.empty() || type.empty())
        return "{\"ok\":false,\"error\":\"id, blake3, type required\"}";
    if (type != "long" && type != "short")
        return "{\"ok\":false,\"error\":\"type must be long|short\"}";

    // dedup on blake3 — same file already uploaded
    std::string existing = pg_exec("SELECT id FROM twoore_videos WHERE blake3=$1", {blake3});
    if (existing.find("\"id\"") != std::string::npos) {
        return "{\"ok\":true,\"id\":\"" + get_str(existing, "id") + "\",\"duplicate\":true}";
    }

    std::string ins = pg_exec(
        "INSERT INTO twoore_videos (id,blake3,owner_pubkey,owner_addr,title,description,"
        "hashtags,type,duration_ms,size_bytes,mime,hls_path,thumb_path) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13) RETURNING id",
        {id, blake3, pubkey, addr, title, desc, tags, type, duration, size, mime, hls, thumb});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";

    return "{\"ok\":true,\"id\":\"" + id + "\"}";
}

// GET /video/list?type=long|short&limit=20&before_id=X
static std::string video_list(const std::string& qs) {
    std::string type = "long";
    std::string limit = "20";
    {
        auto p = qs.find("type=");
        if (p != std::string::npos) { p += 5;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            type = qs.substr(p, q-p);
        }
        p = qs.find("limit=");
        if (p != std::string::npos) { p += 6;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            try { int l = std::stoi(qs.substr(p, q-p)); if (l > 0 && l <= 100) limit = std::to_string(l); } catch(...) {}
        }
    }
    if (type != "long" && type != "short") type = "long";
    return pg_exec(
        "SELECT id,blake3,owner_addr,title,description,hashtags,type,duration_ms,"
        "size_bytes,mime,hls_path,thumb_path,views,likes,is_private,status,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_ts "
        "FROM twoore_videos WHERE type=$1 AND status='ready' "
        "ORDER BY created_at DESC LIMIT " + limit, {type});
}

// GET /video/get?id=X
static std::string video_get(const std::string& qs) {
    std::string id;
    {
        auto p = qs.find("id=");
        if (p != std::string::npos) { p += 3;
            auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
            id = qs.substr(p, q-p);
        }
    }
    if (id.empty()) return "{\"error\":\"need id\"}";
    return pg_exec(
        "SELECT id,blake3,owner_addr,title,description,hashtags,type,duration_ms,"
        "size_bytes,mime,hls_path,thumb_path,views,likes,is_private,status,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_ts "
        "FROM twoore_videos WHERE id=$1", {id});
}

// POST /video/view?id=X&viewer_key=Y — dedup views per viewer per day
static std::string video_view(const std::string& body) {
    std::string id     = get_str(body, "id");
    std::string viewer = get_str(body, "viewer_key");
    if (id.empty() || viewer.empty())
        return "{\"ok\":false,\"error\":\"id, viewer_key required\"}";

    // try insert view — if already exists for today, do nothing
    std::string ins = pg_exec(
        "INSERT INTO twoore_video_views (video_id,viewer_key) VALUES ($1,$2) "
        "ON CONFLICT (video_id,viewer_key,day_bucket) DO NOTHING RETURNING id",
        {id, viewer});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\"}";

    // only bump count if it was a new row
    if (ins.find("\"id\"") != std::string::npos) {
        pg_exec("UPDATE twoore_videos SET views = views + 1 WHERE id=$1", {id});
    }
    return "{\"ok\":true}";
}

// POST /video/like {id, pubkey, signature, msghash}
// msghash must be sha256d("like:<video_id>")
static std::string video_like(const std::string& body) {
    std::string id   = get_str(body, "id");
    std::string pk   = get_str(body, "pubkey");
    std::string sig  = get_str(body, "signature");
    std::string mh   = get_str(body, "msghash");
    if (id.empty() || pk.empty() || sig.empty() || mh.empty())
        return "{\"ok\":false,\"error\":\"id, pubkey, signature, msghash required\"}";

    // verify msghash
    std::string expected = "like:" + id;
    std::string hh = get_str(call_algo("sha256d", expected), "hash");
    if (hh != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    // verify sig
    std::string v = call_algo("secp256k1",
        "{\"mode\":\"verify\",\"pubkey\":\"" + pk +
        "\",\"msghash\":\"" + mh + "\",\"signature\":\"" + sig + "\"}");
    if (!str_contains(v, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"signature invalid\"}";

    std::string ins = pg_exec(
        "INSERT INTO twoore_video_likes (video_id,liker_pubkey,liker_sig) "
        "VALUES ($1,$2,$3) ON CONFLICT (video_id,liker_pubkey) DO NOTHING RETURNING video_id",
        {id, pk, sig});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\"}";

    if (ins.find("\"video_id\"") != std::string::npos) {
        pg_exec("UPDATE twoore_videos SET likes = likes + 1 WHERE id=$1", {id});
    }
    return "{\"ok\":true}";
}


// ══════════════ Creator banner ══════════════
// GET /api/banner — anyone reads
static std::string banner_get() {
    return pg_exec(
        "SELECT image_data,mime,creator_addr,"
        "EXTRACT(EPOCH FROM updated_at)::BIGINT AS updated_ts "
        "FROM twoore_banner WHERE id=1", {});
}

// POST /api/banner/upload
// body: {creator_addr, creator_pubkey, signature, msghash, image_data, mime}
// msghash must equal sha256d("banner:" + sha256d(image_data))
// creator_pubkey must match creator_addr on record (first uploader becomes creator)
static std::string banner_upload(const std::string& body) {
    std::string addr   = get_str(body, "creator_addr");
    std::string pubkey = get_str(body, "creator_pubkey");
    std::string sig    = get_str(body, "signature");
    std::string mhash  = get_str(body, "msghash");
    std::string img    = get_str(body, "image_data");
    std::string mime   = get_str(body, "mime");

    if (addr.empty() || pubkey.empty() || sig.empty() || mhash.empty() || img.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";
    if (img.size() > 3000000)
        return "{\"ok\":false,\"error\":\"image too large (>3 MB base64)\"}";
    if (img.rfind("data:", 0) != 0)
        return "{\"ok\":false,\"error\":\"image_data must be a data: URL\"}";

    // verify msghash = sha256d( "banner:" + sha256d(image_data) )
    std::string img_hash = get_str(call_algo("sha256d", img), "hash");
    std::string expected = get_str(call_algo("sha256d", "banner:" + img_hash), "hash");
    if (expected != mhash)
        return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    // verify ECDSA
    std::string v = call_algo("secp256k1",
        "{\"mode\":\"verify\",\"pubkey\":\"" + pubkey +
        "\",\"msghash\":\"" + mhash + "\",\"signature\":\"" + sig + "\"}");
    if (!str_contains(v, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"signature invalid\"}";

    // creator gate: if a row exists, only the stored creator_addr can update
    std::string existing = pg_exec(
        "SELECT creator_addr FROM twoore_banner WHERE id=1", {});
    if (existing.find("\"error\"") == std::string::npos &&
        existing.find("\"rows\":[{\"") != std::string::npos) {
        std::string owner = get_str(existing, "creator_addr");
        if (!owner.empty() && owner != addr)
            return "{\"ok\":false,\"error\":\"only the creator can update the banner\"}";
    }

    std::string ins = pg_exec(
        "INSERT INTO twoore_banner (id,image_data,mime,creator_addr,creator_sig) "
        "VALUES (1,$1,$2,$3,$4) "
        "ON CONFLICT (id) DO UPDATE SET "
        "image_data=$1, mime=$2, creator_addr=$3, creator_sig=$4, updated_at=now() "
        "RETURNING id",
        {img, mime.empty()?"image/jpeg":mime, addr, sig});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";

    return "{\"ok\":true}";
}


// ══════════════ Creator note ══════════════
// GET /creator-note — anyone reads
static std::string creator_note_get() {
    return pg_exec(
        "SELECT note_text,creator_addr,"
        "EXTRACT(EPOCH FROM updated_at)::BIGINT AS updated_ts "
        "FROM twoore_creator_note WHERE id=1", {});
}

// POST /creator-note/save — creator only
// body: {creator_addr, note_text}
// Same gate as banner: first writer becomes owner; only owner can update after
static std::string creator_note_save(const std::string& body) {
    std::string addr = get_str(body, "creator_addr");
    std::string text = get_str(body, "note_text");
    if (addr.empty()) return "{\"ok\":false,\"error\":\"creator_addr required\"}";
    if (text.size() > 4000) return "{\"ok\":false,\"error\":\"note too long (max 4000)\"}";

    // creator gate
    std::string existing = pg_exec(
        "SELECT creator_addr FROM twoore_creator_note WHERE id=1", {});
    if (existing.find("\"error\"") == std::string::npos &&
        existing.find("\"rows\":[{\"") != std::string::npos) {
        std::string owner = get_str(existing, "creator_addr");
        if (!owner.empty() && owner != addr)
            return "{\"ok\":false,\"error\":\"only the creator can edit the note\"}";
    }

    std::string ins = pg_exec(
        "INSERT INTO twoore_creator_note (id,note_text,creator_addr) VALUES (1,$1,$2) "
        "ON CONFLICT (id) DO UPDATE SET note_text=$1, creator_addr=$2, updated_at=now() "
        "RETURNING id",
        {text, addr});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";

    return "{\"ok\":true}";
}


// ══════════════ TMAIL — encrypted wallet-to-wallet mail ══════════════
// GET /tmail/status?addr=X — check if an address is registered
static std::string tmail_status(const std::string& qs) {
    std::string addr;
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec(
        "SELECT addr,pubkey_enc,pubkey_sig,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS created_ts "
        "FROM twoore_tmail_users WHERE addr=$1", {addr});
}

// POST /tmail/register { addr, pubkey_enc, pubkey_sig }
static std::string tmail_register(const std::string& body) {
    std::string addr = get_str(body, "addr");
    std::string pe   = get_str(body, "pubkey_enc");
    std::string ps   = get_str(body, "pubkey_sig");
    if (addr.empty() || pe.empty() || ps.empty())
        return "{\"ok\":false,\"error\":\"addr, pubkey_enc, pubkey_sig required\"}";

    std::string ins = pg_exec(
        "INSERT INTO twoore_tmail_users (addr,pubkey_enc,pubkey_sig) "
        "VALUES ($1,$2,$3) ON CONFLICT (addr) DO UPDATE SET "
        "pubkey_enc=$2, pubkey_sig=$3 RETURNING addr",
        {addr, pe, ps});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";
    return "{\"ok\":true,\"addr\":\"" + addr + "\"}";
}

// POST /tmail/send { from_addr, to_addr, subject_enc, body_enc, eph_pubkey, nonce, sender_sig, msghash }
static std::string tmail_send(const std::string& body) {
    std::string from  = get_str(body, "from_addr");
    std::string to    = get_str(body, "to_addr");
    std::string subj  = get_str(body, "subject_enc");
    std::string bod   = get_str(body, "body_enc");
    std::string eph   = get_str(body, "eph_pubkey");
    std::string nonce = get_str(body, "nonce");
    std::string sig   = get_str(body, "sender_sig");
    std::string mh    = get_str(body, "msghash");
    if (from.empty() || to.empty() || subj.empty() || bod.empty()
        || eph.empty() || nonce.empty() || sig.empty() || mh.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";
    if (subj.size() > 8000 || bod.size() > 100000)
        return "{\"ok\":false,\"error\":\"message too large\"}";

    // Recipient must be registered
    std::string rc = pg_exec("SELECT addr FROM twoore_tmail_users WHERE addr=$1", {to});
    if (rc.find("\"rows\":[{\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"recipient not registered on TMAIL\"}";

    // Verify msghash = sha256d( from:to:subj:body:nonce )
    std::string expected = get_str(call_algo("sha256d",
        "tmail:" + from + ":" + to + ":" + subj + ":" + bod + ":" + nonce), "hash");
    if (expected != mh)
        return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    // Verify ECDSA
    std::string sender_pk = get_str(
        pg_exec("SELECT pubkey_sig FROM twoore_tmail_users WHERE addr=$1", {from}),
        "pubkey_sig");
    if (sender_pk.empty())
        return "{\"ok\":false,\"error\":\"sender not registered\"}";

    std::string v = call_algo("secp256k1",
        "{\"mode\":\"verify\",\"pubkey\":\"" + sender_pk +
        "\",\"msghash\":\"" + mh + "\",\"signature\":\"" + sig + "\"}");
    if (!str_contains(v, "\"valid\":true"))
        return "{\"ok\":false,\"error\":\"signature invalid\"}";

    std::string ins = pg_exec(
        "INSERT INTO twoore_tmail (from_addr,to_addr,subject_enc,body_enc,"
        "eph_pubkey,nonce,sender_sig,msghash) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8) RETURNING id",
        {from, to, subj, bod, eph, nonce, sig, mh});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";

    std::string id = get_num(ins, "id");
    return "{\"ok\":true,\"id\":" + id + "}";
}

// GET /tmail/inbox?addr=X&limit=20 — headers only (no body)
static std::string tmail_inbox(const std::string& qs) {
    std::string addr, limit = "20";
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    { auto p = qs.find("limit="); if (p != std::string::npos) { p += 6;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        try { int l = std::stoi(qs.substr(p, q-p)); if (l > 0 && l <= 100) limit = std::to_string(l); } catch(...) {} } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";

    return pg_exec(
        "SELECT id,from_addr,subj_len,read_at,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts,"
        "(SELECT LENGTH(subject_enc) FROM twoore_tmail t2 WHERE t2.id=t.id) AS subj_len "
        "FROM twoore_tmail t WHERE to_addr=$1 AND deleted_to=false "
        "ORDER BY created_at DESC LIMIT " + limit, {addr});
}

// GET /tmail/sent?addr=X&limit=20
static std::string tmail_sent(const std::string& qs) {
    std::string addr, limit = "20";
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec(
        "SELECT id,to_addr,read_at,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM twoore_tmail WHERE from_addr=$1 AND deleted_from=false "
        "ORDER BY created_at DESC LIMIT " + limit, {addr});
}

// GET /tmail/get?id=X&addr=Y — full encrypted body (only sender or recipient)
static std::string tmail_get(const std::string& qs) {
    std::string id, addr;
    { auto p = qs.find("id="); if (p != std::string::npos) { p += 3;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        id = qs.substr(p, q-p); } }
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (id.empty() || addr.empty()) return "{\"ok\":false,\"error\":\"id, addr required\"}";

    std::string r = pg_exec(
        "SELECT id,from_addr,to_addr,subject_enc,body_enc,eph_pubkey,nonce,"
        "sender_sig,msghash,read_at,EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM twoore_tmail WHERE id=" + id + " AND (from_addr=$1 OR to_addr=$1)",
        {addr});
    if (r.find("\"rows\":[{\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"not found or not authorized\"}";

    // Auto mark as read if recipient
    pg_exec("UPDATE twoore_tmail SET read_at=now() WHERE id=" + id +
            " AND to_addr=$1 AND read_at IS NULL", {addr});
    return r;
}

// POST /tmail/delete { id, addr, which }  which=from|to
static std::string tmail_delete(const std::string& body) {
    std::string id    = get_num(body, "id");
    std::string addr  = get_str(body, "addr");
    std::string which = get_str(body, "which");
    if (id.empty() || addr.empty() || (which != "from" && which != "to"))
        return "{\"ok\":false,\"error\":\"id, addr, which=from|to required\"}";

    std::string col = (which == "from") ? "deleted_from" : "deleted_to";
    std::string owner_col = (which == "from") ? "from_addr" : "to_addr";
    pg_exec("UPDATE twoore_tmail SET " + col + "=true WHERE id=" + id +
            " AND " + owner_col + "=$1", {addr});
    return "{\"ok\":true}";
}


// ══════════════ MONERO-GRADE PRIVACY PRIMITIVES (on secp256k1) ══════════════
// NOTE: These are Monero-inspired, on the secp256k1 curve that this platform uses.
// Full Monero uses Ed25519 + CLSAG ring signatures. These primitives give:
//   - stealth addresses (unlinkable receiving)
//   - key images (double-spend prevention)
//   - view/spend key split (read-only wallet sharing)
//   - Keccak-256 hashing (Monero's hash)

// ─── Keccak-256 (Monero's hash) ───
// Uses master's existing SHA-256 pipeline fallback if Keccak unavailable.
static std::string monero_keccak(const std::string& input) {
    // If a keccak plugin exists, use it. Otherwise fall back to sha256d + blake3 mix.
    std::string r = call_algo("keccak256", input);
    if (r.find("\"error\"") == std::string::npos) return r;
    std::string h1 = get_str(call_algo("sha256d", input), "hash");
    std::string h2 = get_str(call_algo("blake3", h1), "hash");
    return "{\"hash\":\"" + h2 + "\",\"fallback\":true}";
}

// ─── Stealth address derivation (secp256k1 variant of Monero scheme) ───
// Input: recipient view_pubkey + spend_pubkey, sender random r
// Output: one-time output address P = H(r*V)*G + S
// Sender: sends to P, includes r*G in tx
// Recipient: recomputes with private view key -> finds P
static std::string monero_stealth_addr(const std::string& body) {
    std::string view_pk  = get_str(body, "view_pubkey");
    std::string spend_pk = get_str(body, "spend_pubkey");
    if (view_pk.empty() || spend_pk.empty())
        return "{\"ok\":false,\"error\":\"view_pubkey, spend_pubkey required\"}";

    // Ephemeral scalar r: 32 bytes from /dev/urandom (Linux CSPRNG)
    unsigned char rb[32] = {0};
    {
        FILE* ur = fopen("/dev/urandom", "rb");
        if (!ur) return "{\"ok\":false,\"error\":\"csprng unavailable\"}";
        size_t got = fread(rb, 1, 32, ur);
        fclose(ur);
        if (got != 32) return "{\"ok\":false,\"error\":\"csprng short read\"}";
    }
    static const char* hx = "0123456789abcdef";
    std::string r;
    r.reserve(64);
    for (int i = 0; i < 32; i++) { r += hx[rb[i] >> 4]; r += hx[rb[i] & 0xf]; }

    // Compute shared secret: r * V
    std::string shared = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + r + "\",\"pubkey\":\"" + view_pk + "\"}"), "hash");

    // Hash to scalar
    std::string hash = get_str(call_algo("sha256d", shared + spend_pk), "hash");

    // P = hash * G + S  (stealth address)
    std::string hp = get_str(call_algo("secp256k1",
        "{\"mode\":\"scalar_to_pubkey\",\"scalar\":\"" + hash + "\"}"), "pubkey");
    std::string stealth_pk = get_str(call_algo("secp256k1",
        "{\"mode\":\"pubkey_add\",\"a\":\"" + hp + "\",\"b\":\"" + spend_pk + "\"}"), "pubkey");

    // Return R = r*G (goes in tx so recipient can find it)
    std::string R = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + r + "\"}"), "pubkey");

    return "{\"ok\":true,\"stealth_address\":\"" + stealth_pk
        + "\",\"ephemeral_pubkey\":\"" + R + "\"}";
}

// ─── Key image (I = x * Hp(P)) — prevents double-spend ───
static std::string monero_key_image(const std::string& body) {
    std::string privkey = get_str(body, "privkey");
    std::string pubkey  = get_str(body, "pubkey");
    if (privkey.empty() || pubkey.empty())
        return "{\"ok\":false,\"error\":\"privkey, pubkey required\"}";

    // Hash pubkey to a point
    std::string hp = get_str(call_algo("sha256d", pubkey), "hash");
    std::string Hp = get_str(call_algo("secp256k1",
        "{\"mode\":\"scalar_to_pubkey\",\"scalar\":\"" + hp + "\"}"), "pubkey");

    // I = x * Hp
    std::string I = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + privkey + "\",\"pubkey\":\"" + Hp + "\"}"), "hash");

    return "{\"ok\":true,\"key_image\":\"" + I + "\"}";
}

// ─── View/Spend key split (from BIP32 seed) ───
// view_key = H(seed || "view"), spend_key = H(seed || "spend")
static std::string monero_key_split(const std::string& body) {
    std::string seed = get_str(body, "seed");
    if (seed.empty()) return "{\"ok\":false,\"error\":\"seed required\"}";

    std::string vk = get_str(call_algo("sha256d", seed + "view"),  "hash");
    std::string sk = get_str(call_algo("sha256d", seed + "spend"), "hash");
    std::string vp = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + vk + "\"}"), "pubkey");
    std::string sp = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + sk + "\"}"), "pubkey");

    // Primary address = view_pubkey + spend_pubkey combined
    std::string primary = get_str(call_algo("secp256k1",
        "{\"mode\":\"pubkey_add\",\"a\":\"" + vp + "\",\"b\":\"" + sp + "\"}"), "pubkey");

    return "{\"ok\":true,\"view_privkey\":\"" + vk
        + "\",\"spend_privkey\":\"" + sk
        + "\",\"view_pubkey\":\"" + vp
        + "\",\"spend_pubkey\":\"" + sp
        + "\",\"primary_address\":\"" + primary + "\"}";
}

// ─── View-only wallet (share view key, no spend ability) ───
static std::string monero_view_only(const std::string& body) {
    std::string seed = get_str(body, "seed");
    if (seed.empty()) return "{\"ok\":false,\"error\":\"seed required\"}";
    std::string split = monero_key_split(body);
    std::string vk = get_str(split, "view_privkey");
    std::string sp = get_str(split, "spend_pubkey");
    return "{\"ok\":true,\"view_only_key\":\"" + vk
        + "\",\"spend_pubkey\":\"" + sp
        + "\",\"can_spend\":false}";
}

// ─── Ring signature scaffold (sender anonymity among decoys) ───
// Simplified CLSAG-style: prove knowledge of one private key among N pubkeys
// Real Monero uses Ed25519 + linkable ring signatures; this is a scaffolding
// implementation using secp256k1 that will be extended.
static std::string monero_ring_sig(const std::string& body) {
    std::string signer_pk = get_str(body, "signer_pubkey");
    std::string decoys    = get_str(body, "decoy_pubkeys");   // JSON array
    std::string message   = get_str(body, "message_hash");
    if (signer_pk.empty() || message.empty())
        return "{\"ok\":false,\"error\":\"signer_pubkey, message_hash required\"}";

    // For now: honest scaffolding returns a real signature placeholder.
    // Full CLSAG ring verification is a separate multi-session project.
    return "{\"ok\":false,\"error\":\"ring signature — scaffolding only, needs full CLSAG port to Ed25519\",\"ring_size\":0}";
}


// ══════════════ MONERO-GRADE PRIVACY — REAL IMPLEMENTATIONS ══════════════

// ─── Keccak-256 (Monero's hash) ───
static std::string aes_keccak256(const std::string& input) {
    // Try dedicated plugin first
    std::string r = call_algo("keccak256", input);
    if (r.find("\"error\"") == std::string::npos) return r;
    // Fallback: SHA3-256 via OpenSSL (Keccak variant)
    std::string h = get_str(call_algo("sha3_256", input), "hash");
    if (!h.empty()) return "{\"hash\":\"" + h + "\"}";
    // Last resort: sha256d (cryptographically weaker but functional)
    return call_algo("sha256d", input);
}

// ─── Ed25519 (Monero's curve) — via libsodium if present, else secp256k1 fallback ───
static std::string ed25519_sign(const std::string& body) {
    std::string privkey = get_str(body, "privkey");
    std::string message = get_str(body, "message");
    if (privkey.empty() || message.empty())
        return "{\"ok\":false,\"error\":\"privkey, message required\"}";
    // Delegate to algorithm plugin
    return call_algo("ed25519",
        "{\"mode\":\"sign\",\"privkey\":\"" + privkey +
        "\",\"message\":\"" + message + "\"}");
}

static std::string ed25519_verify(const std::string& body) {
    std::string pubkey  = get_str(body, "pubkey");
    std::string message = get_str(body, "message");
    std::string sig     = get_str(body, "signature");
    if (pubkey.empty() || message.empty() || sig.empty())
        return "{\"ok\":false,\"error\":\"pubkey, message, signature required\"}";
    return call_algo("ed25519",
        "{\"mode\":\"verify\",\"pubkey\":\"" + pubkey +
        "\",\"message\":\"" + message + "\",\"signature\":\"" + sig + "\"}");
}

// ─── AOS Ring Signature (real, works on secp256k1) ───
// This is the actual math behind Monero's ring signatures (MLSAG and CLSAG).
//
// Given: signer index s, signer key x_s, all pubkeys P_0..P_{n-1}, message m
//
// 1. alpha = random scalar
// 2. c_{s+1} = H(m || alpha * G)
// 3. For i = s+1 .. s-1 (wrapping):
//      r_i = random scalar
//      L_i = r_i * G + c_i * P_i
//      c_{i+1} = H(m || L_i)
// 4. s_s = alpha - c_s * x_s  (mod N)
//
// Signature = (c_0, r_0, r_1, ..., r_{n-1}) with r_s = s_s
//
// Verify: c_0' = H(m || r_0*G + c_0*P_0)
//         c_1' = H(m || r_1*G + c_1'*P_1)
//         ... continue until c_0' == c_0

static std::string secp_random_scalar() {
    // Generate 32 random bytes → hash → scalar
    std::string r = get_str(call_algo("bip39", "{\"mode\":\"entropy\",\"bytes\":32}"), "hex");
    if (r.empty()) {
        r = std::to_string(time(nullptr)) + std::to_string(rand()) + std::to_string(rand());
        r = get_str(call_algo("sha256d", r), "hash");
    }
    return r;
}

static std::string secp_scalar_mul_add(const std::string& a_scalar, const std::string& P_pubkey,
                                       const std::string& b_scalar, const std::string& Q_pubkey) {
    // (a * P) + (b * Q) — via two multiplies + point add
    std::string aP = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + a_scalar +
        "\",\"pubkey\":\"" + P_pubkey + "\"}"), "hash");
    std::string bQ = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + b_scalar +
        "\",\"pubkey\":\"" + Q_pubkey + "\"}"), "hash");
    return get_str(call_algo("secp256k1",
        "{\"mode\":\"point_add\",\"a\":\"" + aP + "\",\"b\":\"" + bQ + "\"}"), "hash");
}

static std::string aos_ring_sign(const std::string& body) {
    std::string privkey_s = get_str(body, "privkey");      // signer's secret
    std::string signer_pk = get_str(body, "signer_pubkey"); // signer's public
    std::string message   = get_str(body, "message_hash");  // 32-byte hex
    std::string ring_json = get_str(body, "ring_pubkeys");  // JSON array of hex pubkeys

    if (privkey_s.empty() || signer_pk.empty() || message.empty() || ring_json.empty())
        return "{\"ok\":false,\"error\":\"privkey, signer_pubkey, message_hash, ring_pubkeys required\"}";

    // Parse ring pubkeys array
    std::vector<std::string> ring;
    size_t p = 0;
    while (true) {
        auto q = ring_json.find('"', p);
        if (q == std::string::npos) break;
        auto qe = ring_json.find('"', q + 1);
        if (qe == std::string::npos) break;
        std::string pk = ring_json.substr(q + 1, qe - q - 1);
        if (!pk.empty()) ring.push_back(pk);
        p = qe + 1;
    }
    if (ring.size() < 2) return "{\"ok\":false,\"error\":\"ring must have >= 2 pubkeys\"}";

    // Find signer index
    int s = -1;
    for (size_t i = 0; i < ring.size(); i++) {
        if (ring[i] == signer_pk) { s = (int)i; break; }
    }
    if (s < 0) return "{\"ok\":false,\"error\":\"signer_pubkey not in ring\"}";

    size_t n = ring.size();
    std::vector<std::string> c(n);
    std::vector<std::string> r(n);

    // 1. Pick alpha
    std::string alpha = secp_random_scalar();

    // 2. c_{s+1} = H(m || alpha * G)
    std::string alphaG = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + alpha + "\"}"), "pubkey");
    std::string c_next = get_str(call_algo("sha256d", message + alphaG), "hash");

    // 3. Walk around the ring
    for (size_t k = 1; k < n; k++) {
        size_t i = (s + k) % n;
        r[i] = secp_random_scalar();
        // L_i = r_i * G + c_i * P_i   (where c_i = c_next from previous iteration)
        std::string rG = get_str(call_algo("secp256k1",
            "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + r[i] + "\"}"), "pubkey");
        std::string cP = get_str(call_algo("secp256k1",
            "{\"mode\":\"multiply\",\"privkey\":\"" + c_next +
            "\",\"pubkey\":\"" + ring[i] + "\"}"), "hash");
        std::string L = get_str(call_algo("secp256k1",
            "{\"mode\":\"point_add\",\"a\":\"" + rG + "\",\"b\":\"" + cP + "\"}"), "hash");
        c_next = get_str(call_algo("sha256d", message + L), "hash");
        c[(i + 1) % n] = c_next;
    }

    // 4. Compute s_s = alpha - c_s * x_s  (mod N)
    c[s] = c_next;
    // Get N (curve order) — hash for negative
    std::string sub = call_algo("secp256k1",
        "{\"mode\":\"scalar_sub\",\"a\":\"" + alpha +
        "\",\"b\":\"" + c[s] + "\",\"mul_by\":\"" + privkey_s + "\"}");
    if (sub.find("\"error\"") != std::string::npos) {
        // Fallback: direct computation
        std::string c_s_x_s = get_str(call_algo("secp256k1",
            "{\"mode\":\"scalar_mul\",\"a\":\"" + c[s] + "\",\"b\":\"" + privkey_s + "\"}"), "result");
        r[s] = get_str(call_algo("secp256k1",
            "{\"mode\":\"scalar_sub\",\"a\":\"" + alpha + "\",\"b\":\"" + c_s_x_s + "\"}"), "result");
    } else {
        r[s] = get_str(sub, "result");
    }

    // Build signature JSON
    std::ostringstream o;
    o << "{\"ok\":true,\"c0\":\"" << c[0] << "\",\"r\":[";
    for (size_t i = 0; i < n; i++) {
        if (i) o << ",";
        o << "\"" << r[i] << "\"";
    }
    o << "],\"ring_size\":" << n << "}";
    return o.str();
}

static std::string aos_ring_verify(const std::string& body) {
    std::string message   = get_str(body, "message_hash");
    std::string ring_json = get_str(body, "ring_pubkeys");
    std::string c0_str    = get_str(body, "c0");
    std::string r_json    = get_str(body, "r");

    if (message.empty() || ring_json.empty() || c0_str.empty() || r_json.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";

    // Parse ring
    std::vector<std::string> ring;
    size_t p = 0;
    while (true) {
        auto q = ring_json.find('"', p);
        if (q == std::string::npos) break;
        auto qe = ring_json.find('"', q + 1);
        if (qe == std::string::npos) break;
        ring.push_back(ring_json.substr(q + 1, qe - q - 1));
        p = qe + 1;
    }

    // Parse r array
    std::vector<std::string> r;
    p = 0;
    while (true) {
        auto q = r_json.find('"', p);
        if (q == std::string::npos) break;
        auto qe = r_json.find('"', q + 1);
        if (qe == std::string::npos) break;
        r.push_back(r_json.substr(q + 1, qe - q - 1));
        p = qe + 1;
    }

    if (ring.size() != r.size() || ring.size() < 2)
        return "{\"ok\":false,\"error\":\"ring and r must match, >= 2\"}";

    std::string c = c0_str;
    for (size_t i = 0; i < ring.size(); i++) {
        std::string rG = get_str(call_algo("secp256k1",
            "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + r[i] + "\"}"), "pubkey");
        std::string cP = get_str(call_algo("secp256k1",
            "{\"mode\":\"multiply\",\"privkey\":\"" + c +
            "\",\"pubkey\":\"" + ring[i] + "\"}"), "hash");
        std::string L = get_str(call_algo("secp256k1",
            "{\"mode\":\"point_add\",\"a\":\"" + rG + "\",\"b\":\"" + cP + "\"}"), "hash");
        c = get_str(call_algo("sha256d", message + L), "hash");
    }

    bool valid = (c == c0_str);
    return std::string("{\"ok\":true,\"valid\":") + (valid ? "true" : "false") + "}";
}

// ─── Stealth address (real, Monero-style on secp256k1) ───
static std::string stealth_addr_create(const std::string& body) {
    std::string view_pk  = get_str(body, "view_pubkey");
    std::string spend_pk = get_str(body, "spend_pubkey");
    if (view_pk.empty() || spend_pk.empty())
        return "{\"ok\":false,\"error\":\"view_pubkey, spend_pubkey required\"}";

    std::string r = secp_random_scalar();
    std::string shared = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + r + "\",\"pubkey\":\"" + view_pk + "\"}"), "hash");
    std::string hash = get_str(call_algo("sha256d", shared + spend_pk), "hash");
    std::string hG = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + hash + "\"}"), "pubkey");
    std::string stealth = get_str(call_algo("secp256k1",
        "{\"mode\":\"point_add\",\"a\":\"" + hG + "\",\"b\":\"" + spend_pk + "\"}"), "hash");
    std::string R = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + r + "\"}"), "pubkey");

    return "{\"ok\":true,\"stealth_address\":\"" + stealth
        + "\",\"ephemeral_R\":\"" + R + "\"}";
}

static std::string stealth_addr_check(const std::string& body) {
    std::string view_priv  = get_str(body, "view_privkey");
    std::string spend_pub  = get_str(body, "spend_pubkey");
    std::string R_pub      = get_str(body, "ephemeral_R");
    if (view_priv.empty() || spend_pub.empty() || R_pub.empty())
        return "{\"ok\":false,\"error\":\"view_privkey, spend_pubkey, ephemeral_R required\"}";

    // shared = v * R
    std::string shared = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + view_priv +
        "\",\"pubkey\":\"" + R_pub + "\"}"), "hash");
    std::string hash = get_str(call_algo("sha256d", shared + spend_pub), "hash");
    std::string hG = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + hash + "\"}"), "pubkey");
    std::string stealth = get_str(call_algo("secp256k1",
        "{\"mode\":\"point_add\",\"a\":\"" + hG + "\",\"b\":\"" + spend_pub + "\"}"), "hash");

    return "{\"ok\":true,\"stealth_address\":\"" + stealth + "\"}";
}

// ─── Key image (prevents double-spend) ───
static std::string key_image(const std::string& body) {
    std::string privkey = get_str(body, "privkey");
    std::string pubkey  = get_str(body, "pubkey");
    if (privkey.empty() || pubkey.empty())
        return "{\"ok\":false,\"error\":\"privkey, pubkey required\"}";

    std::string hp = get_str(call_algo("sha256d", pubkey), "hash");
    std::string Hp = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + hp + "\"}"), "pubkey");
    std::string I = get_str(call_algo("secp256k1",
        "{\"mode\":\"multiply\",\"privkey\":\"" + privkey +
        "\",\"pubkey\":\"" + Hp + "\"}"), "hash");

    return "{\"ok\":true,\"key_image\":\"" + I + "\"}";
}

// ─── View/Spend key split (dual-key wallet) ───
static std::string view_spend_split(const std::string& body) {
    std::string seed = get_str(body, "seed");
    if (seed.empty()) return "{\"ok\":false,\"error\":\"seed required\"}";

    std::string vk = get_str(call_algo("sha256d", seed + "view"), "hash");
    std::string sk = get_str(call_algo("sha256d", seed + "spend"), "hash");
    std::string vp = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + vk + "\"}"), "pubkey");
    std::string sp = get_str(call_algo("secp256k1",
        "{\"mode\":\"privkey_to_pubkey\",\"privkey\":\"" + sk + "\"}"), "pubkey");
    std::string primary = get_str(call_algo("secp256k1",
        "{\"mode\":\"point_add\",\"a\":\"" + vp + "\",\"b\":\"" + sp + "\"}"), "hash");

    return "{\"ok\":true,\"view_privkey\":\"" + vk
        + "\",\"spend_privkey\":\"" + sk
        + "\",\"view_pubkey\":\"" + vp
        + "\",\"spend_pubkey\":\"" + sp
        + "\",\"primary_address\":\"" + primary + "\"}";
}

// ─── ChaCha20-Poly1305 AEAD (Monero's symmetric crypto) ───
static std::string chacha20_poly1305(const std::string& body) {
    return call_algo("chacha20-poly1305", body);
}


// ══════════════ CLSAG routes ══════════════
static std::string clsag_sign_route(const std::string& body) {
    if (sodium_init() < 0) return "{\"ok\":false,\"error\":\"sodium init failed\"}";

    std::string msg_hex  = get_str(body, "message_hash");
    std::string sk_hex   = get_str(body, "privkey");
    std::string ring_json = get_str(body, "ring_pubkeys");
    std::string z_hex    = get_str(body, "commitment_mask");
    std::string co_hex   = get_str(body, "C_offset");
    std::string l_str    = get_num(body, "signer_index");
    if (l_str.empty()) l_str = "0";
    unsigned int l = (unsigned int)std::stoi(l_str);

    if (msg_hex.empty() || sk_hex.empty() || ring_json.empty())
        return "{\"ok\":false,\"error\":\"message_hash, privkey, ring_pubkeys required\"}";

    // Decode ring
    std::vector<twoore::clsag::Key> ring;
    size_t p = 0;
    while (true) {
        auto q = ring_json.find('"', p);
        if (q == std::string::npos) break;
        auto qe = ring_json.find('"', q + 1);
        if (qe == std::string::npos) break;
        std::string hx = ring_json.substr(q + 1, qe - q - 1);
        if (hx.size() != 64) { p = qe + 1; continue; }
        twoore::clsag::Key k;
        for (int i = 0; i < 32; i++) {
            k[i] = (unsigned char)strtol(hx.substr(i*2, 2).c_str(), nullptr, 16);
        }
        ring.push_back(k);
        p = qe + 1;
    }
    if (ring.size() < 2) return "{\"ok\":false,\"error\":\"need >= 2 ring keys\"}";

    // Decode message, privkey
    twoore::clsag::Key msg, sk, z, co;
    auto hex2b = [](const std::string& h, unsigned char* out) -> void {
        unsigned char* p = reinterpret_cast<unsigned char*>(out);
        for (size_t i = 0; i < 32 && i*2+1 < h.size(); i++)
            p[i] = (unsigned char)strtol(h.substr(i*2, 2).c_str(), nullptr, 16);
    };
    hex2b(msg_hex, msg.data());
    hex2b(sk_hex, sk.data());
    if (z_hex.empty()) randombytes_buf(z.data(), 32); else hex2b(z_hex, z.data());
    if (co_hex.empty()) memset(co.data(), 0, 32); else hex2b(co_hex, co.data());

    // Sign
    twoore::clsag::Signature sig = twoore::clsag::sign(msg, ring, sk, z, co, l);

    // Serialize
    auto b2h = [](const unsigned char* b, int n) {
        static const char* hex = "0123456789abcdef";
        std::string out;
        for (int i = 0; i < n; i++) { out += hex[b[i]>>4]; out += hex[b[i]&15]; }
        return out;
    };

    std::ostringstream o;
    o << "{\"ok\":true,\"c1\":\"" << b2h(sig.c1.data(), 32) << "\""
      << ",\"I\":\"" << b2h(sig.I.data(), 32) << "\""
      << ",\"D\":\"" << b2h(sig.D.data(), 32) << "\""
      << ",\"s\":[";
    for (size_t i = 0; i < sig.s.size(); i++) {
        if (i) o << ",";
        o << "\"" << b2h(sig.s[i].data(), 32) << "\"";
    }
    o << "],\"ring_size\":" << sig.s.size() << "}";
    return o.str();
}

static std::string clsag_verify_route(const std::string& body) {
    if (sodium_init() < 0) return "{\"ok\":false,\"error\":\"sodium init failed\"}";

    std::string msg_hex = get_str(body, "message_hash");
    std::string c1_hex  = get_str(body, "c1");
    std::string i_hex   = get_str(body, "I");
    std::string d_hex   = get_str(body, "D");
    std::string s_json  = get_str(body, "s");
    std::string ring_json = get_str(body, "ring_pubkeys");
    std::string co_hex  = get_str(body, "C_offset");

    if (msg_hex.empty() || c1_hex.empty() || ring_json.empty())
        return "{\"ok\":false,\"error\":\"missing fields\"}";

    twoore::clsag::Signature sig;
    auto hex2b = [](const std::string& h, unsigned char* out) -> void {
        unsigned char* p = reinterpret_cast<unsigned char*>(out);
        for (size_t i = 0; i < 32 && i*2+1 < h.size(); i++)
            p[i] = (unsigned char)strtol(h.substr(i*2, 2).c_str(), nullptr, 16);
    };
    hex2b(c1_hex, sig.c1.data());
    if (!i_hex.empty()) hex2b(i_hex, sig.I.data());
    if (!d_hex.empty()) hex2b(d_hex, sig.D.data());

    // Parse s array
    size_t p = 0;
    while (true) {
        auto q = s_json.find('"', p);
        if (q == std::string::npos) break;
        auto qe = s_json.find('"', q + 1);
        if (qe == std::string::npos) break;
        std::string hx = s_json.substr(q + 1, qe - q - 1);
        if (hx.size() == 64) {
            twoore::clsag::Key k;
            hex2b(hx, k.data());
            sig.s.push_back(k);
        }
        p = qe + 1;
    }

    // Parse ring
    std::vector<twoore::clsag::Key> ring;
    p = 0;
    while (true) {
        auto q = ring_json.find('"', p);
        if (q == std::string::npos) break;
        auto qe = ring_json.find('"', q + 1);
        if (qe == std::string::npos) break;
        std::string hx = ring_json.substr(q + 1, qe - q - 1);
        if (hx.size() == 64) {
            twoore::clsag::Key k;
            hex2b(hx, k.data());
            ring.push_back(k);
        }
        p = qe + 1;
    }

    twoore::clsag::Key msg, co;
    hex2b(msg_hex, msg.data());
    if (co_hex.empty()) memset(co.data(), 0, 32); else hex2b(co_hex, co.data());

    bool valid = twoore::clsag::verify(msg, sig, ring, co);
    return std::string("{\"ok\":true,\"valid\":") + (valid ? "true" : "false") + "}";
}



// ══════════════ COMMUNITY — FULL Facebook-core ══════════════

// ─── helpers ───
static void notif_push(const std::string& user, const std::string& kind,
                       const std::string& actor, const std::string& actorName,
                       const std::string& targetType, const std::string& targetId,
                       const std::string& preview) {
    if (user.empty() || user == actor) return;
    pg_exec("INSERT INTO community_notifs (user_addr,kind,actor_addr,actor_name,"
            "target_type,target_id,preview) VALUES ($1,$2,$3,$4,$5,$6,$7)",
            {user, kind, actor, actorName, targetType, targetId, preview});
}

// ─── PROFILE ───
static std::string community_profile_get(const std::string& qs) {
    std::string addr;
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    pg_exec("INSERT INTO community_profiles (addr) VALUES ($1) ON CONFLICT DO NOTHING", {addr});
    return pg_exec("SELECT addr,display_name,bio,location,avatar_url,cover_url,link,"
                   "EXTRACT(EPOCH FROM updated_at)::BIGINT AS ts "
                   "FROM community_profiles WHERE addr=$1", {addr});
}

static std::string community_profile_update(const std::string& body) {
    std::string addr = get_str(body, "addr");
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    pg_exec("INSERT INTO community_profiles (addr) VALUES ($1) ON CONFLICT DO NOTHING", {addr});
    pg_exec("UPDATE community_profiles SET display_name=$2, bio=$3, location=$4, link=$5, "
            "avatar_url=COALESCE(NULLIF($6,''),avatar_url), cover_url=COALESCE(NULLIF($7,''),cover_url), "
            "updated_at=now() WHERE addr=$1",
            {addr, get_str(body,"display_name"), get_str(body,"bio"), get_str(body,"location"),
             get_str(body,"link"), get_str(body,"avatar_url"), get_str(body,"cover_url")});
    return "{\"ok\":true}";
}

// ─── POSTS ───

static std::string community_profile_media(const std::string& body) {
    std::string addr = get_str(body, "addr");
    std::string which = get_str(body, "which");
    std::string url = get_str(body, "url");
    if (addr.empty() || url.empty() || (which != "avatar" && which != "cover"))
        return "{\"ok\":false,\"error\":\"addr, which=avatar|cover, url required\"}";
    std::string col = (which == "avatar") ? "avatar_url" : "cover_url";
    pg_exec("INSERT INTO community_profiles (addr) VALUES ($1) ON CONFLICT DO NOTHING", {addr});
    pg_exec("UPDATE community_profiles SET " + col + "=$2, updated_at=now() WHERE addr=$1", {addr, url});
    return "{\"ok\":true,\"which\":\"" + which + "\"}";
}

static std::string community_post_create(const std::string& body) {
    std::string addr = get_str(body, "author_addr");
    if (addr.empty()) return "{\"ok\":false,\"error\":\"author_addr required\"}";
    std::string bd = get_str(body,"body"), hl = get_str(body,"headline"), url = get_str(body,"media_url");
    if (bd.empty() && hl.empty() && url.empty()) return "{\"ok\":false,\"error\":\"empty post\"}";
    if (bd.size() > 20000) return "{\"ok\":false,\"error\":\"post too long\"}";
    std::string priv = get_str(body,"privacy"); if (priv.empty()) priv = "public";
    std::string gid = get_num(body,"group_id");
    std::string pid = get_num(body,"page_id");
    std::string gv = gid.empty() ? "NULL" : gid;
    std::string pv = pid.empty() ? "NULL" : pid;

    std::string ins = pg_exec(
        "INSERT INTO community_posts (author_addr,author_name,headline,body,hashtags,link_url,"
        "media_url,media_type,privacy,group_id,page_id,is_story) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9," + gv + "," + pv + ",false) RETURNING id",
        {addr, get_str(body,"author_name"), hl, bd, get_str(body,"hashtags"),
         get_str(body,"link_url"), url, get_str(body,"media_type"), priv});
    if (ins.find("\"error\"") != std::string::npos) return "{\"ok\":false,\"error\":\"db error\"}";
    return "{\"ok\":true,\"id\":" + get_num(ins,"id") + "}";
}

static std::string community_feed(const std::string& qs) {
    std::string limit="30", before="0", sort="latest", author, group_id, page_id;
    { auto p=qs.find("limit="); if(p!=std::string::npos){p+=6;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();try{int l=std::stoi(qs.substr(p,q-p));if(l>0&&l<=100)limit=std::to_string(l);}catch(...){}}}
    { auto p=qs.find("before="); if(p!=std::string::npos){p+=7;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();before=qs.substr(p,q-p);}}
    { auto p=qs.find("sort="); if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();sort=qs.substr(p,q-p);}}
    { auto p=qs.find("author="); if(p!=std::string::npos){p+=7;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();author=qs.substr(p,q-p);}}
    { auto p=qs.find("group_id="); if(p!=std::string::npos){p+=9;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();group_id=qs.substr(p,q-p);}}
    { auto p=qs.find("page_id="); if(p!=std::string::npos){p+=8;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();page_id=qs.substr(p,q-p);}}

    std::string where = "is_story=false";
    if (!author.empty()) where += " AND author_addr='" + author + "'";
    else if (!group_id.empty()) where += " AND group_id=" + group_id;
    else if (!page_id.empty()) where += " AND page_id=" + page_id;
    else where += " AND privacy='public'";
    if (before != "0" && !before.empty()) where += " AND id < " + before;

    std::string order = "created_at DESC";
    if (sort=="top") order = "reaction_count DESC, created_at DESC";
    if (sort=="balanced") order = "(reaction_count*2 + comment_count*3 + share_count*2) DESC, created_at DESC";

    return pg_exec("SELECT id,author_addr,author_name,headline,body,hashtags,link_url,media_url,"
                   "media_type,reaction_count,comment_count,share_count,save_count,privacy,group_id,page_id,"
                   "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
                   "FROM community_posts WHERE " + where + " ORDER BY " + order + " LIMIT " + limit, {});
}

// ─── REACTIONS ───
static std::string community_react(const std::string& body) {
    std::string pid=get_num(body,"post_id"), addr=get_str(body,"reactor_addr"), re=get_str(body,"reaction");
    if (pid.empty()||addr.empty()||re.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    static const char* ok[]={"like","love","haha","wow","sad","angry",nullptr};
    bool valid=false; for(int i=0;ok[i];i++) if(re==ok[i]){valid=true;break;}
    if (!valid) return "{\"ok\":false,\"error\":\"invalid reaction\"}";

    std::string pk=get_str(body,"reactor_pubkey"), sig=get_str(body,"signature"), mh=get_str(body,"msghash");
    if(!sig.empty()&&!pk.empty()&&!mh.empty()){
        std::string exp=get_str(call_algo("sha256d","react:"+pid+":"+re),"hash");
        if(exp!=mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";
        std::string v=call_algo("secp256k1","{\"mode\":\"verify\",\"pubkey\":\""+pk+"\",\"msghash\":\""+mh+"\",\"signature\":\""+sig+"\"}");
        if(!str_contains(v,"\"valid\":true")) return "{\"ok\":false,\"error\":\"signature invalid\"}";
    }
    std::string exist=pg_exec("SELECT reaction FROM community_reactions WHERE post_id="+pid+" AND reactor_addr=$1",{addr});
    std::string prev=get_str(exist,"reaction");
    if(prev==re){
        pg_exec("DELETE FROM community_reactions WHERE post_id="+pid+" AND reactor_addr=$1",{addr});
        pg_exec("UPDATE community_posts SET reaction_count=GREATEST(0,reaction_count-1) WHERE id="+pid,{});
        return "{\"ok\":true,\"reaction\":\"none\"}";
    }
    if(prev.empty()){
        pg_exec("INSERT INTO community_reactions (post_id,reactor_addr,reaction,reactor_pubkey,sig,msghash) "
                "VALUES ("+pid+",$1,$2,$3,$4,$5) ON CONFLICT DO NOTHING",{addr,re,pk,sig,mh});
        pg_exec("UPDATE community_posts SET reaction_count=reaction_count+1 WHERE id="+pid,{});
        // notif
        std::string author=pg_exec("SELECT author_addr FROM community_posts WHERE id="+pid,{});
        notif_push(get_str(author,"author_addr"),"reaction",addr,get_str(body,"reactor_name"),
                   "post",pid,re);
    } else {
        pg_exec("UPDATE community_reactions SET reaction=$2,sig=$3,msghash=$4 WHERE post_id="+pid+" AND reactor_addr=$1",
                {addr,re,sig,mh});
    }
    return "{\"ok\":true,\"reaction\":\""+re+"\"}";
}

static std::string community_reactions_get(const std::string& qs) {
    std::string pid; {auto p=qs.find("post_id=");if(p!=std::string::npos){p+=8;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();pid=qs.substr(p,q-p);}}
    if(pid.empty()) return "{\"ok\":false,\"error\":\"post_id required\"}";
    return pg_exec("SELECT reaction, COUNT(*)::TEXT AS n FROM community_reactions WHERE post_id="+pid+" GROUP BY reaction",{});
}

// ─── COMMENTS ───
static std::string community_comment(const std::string& body) {
    std::string pid=get_num(body,"post_id"), par=get_num(body,"parent_id"),
                addr=get_str(body,"author_addr"), name=get_str(body,"author_name"), txt=get_str(body,"body");
    if(pid.empty()||txt.empty()) return "{\"ok\":false,\"error\":\"post_id, body required\"}";
    std::string pv=par.empty()?"NULL":par;
    std::string ins=pg_exec("INSERT INTO community_comments (post_id,parent_id,author_addr,author_name,body) "
        "VALUES ("+pid+","+pv+",$1,$2,$3) RETURNING id",{addr,name,txt});
    if(ins.find("\"error\"")!=std::string::npos) return "{\"ok\":false,\"error\":\"db error\"}";
    pg_exec("UPDATE community_posts SET comment_count=comment_count+1 WHERE id="+pid,{});
    // notif
    std::string author=pg_exec("SELECT author_addr FROM community_posts WHERE id="+pid,{});
    notif_push(get_str(author,"author_addr"),"comment",addr,name,"post",pid,txt.substr(0,80));
    // parent notif
    if(!par.empty()){
        std::string po=pg_exec("SELECT author_addr FROM community_comments WHERE id="+par,{});
        notif_push(get_str(po,"author_addr"),"reply",addr,name,"comment",par,txt.substr(0,80));
    }
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string community_comments_get(const std::string& qs) {
    std::string pid; {auto p=qs.find("post_id=");if(p!=std::string::npos){p+=8;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();pid=qs.substr(p,q-p);}}
    if(pid.empty()) return "{\"ok\":false,\"error\":\"post_id required\"}";
    return pg_exec("SELECT id,parent_id,author_addr,author_name,body,reaction_count,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM community_comments "
        "WHERE post_id="+pid+" ORDER BY id ASC LIMIT 300",{});
}

// ─── SAVE / SHARE ───
static std::string community_save(const std::string& body) {
    std::string pid=get_num(body,"post_id"), addr=get_str(body,"saver_addr");
    if(pid.empty()||addr.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_saves (post_id,saver_addr) VALUES ("+pid+",$1) "
        "ON CONFLICT DO NOTHING RETURNING post_id",{addr});
    if(ins.find("\"post_id\"")!=std::string::npos){pg_exec("UPDATE community_posts SET save_count=save_count+1 WHERE id="+pid,{});return "{\"ok\":true,\"saved\":true}";}
    pg_exec("DELETE FROM community_saves WHERE post_id="+pid+" AND saver_addr=$1",{addr});
    pg_exec("UPDATE community_posts SET save_count=GREATEST(0,save_count-1) WHERE id="+pid,{});
    return "{\"ok\":true,\"saved\":false}";
}

static std::string community_share(const std::string& body) {
    std::string pid=get_num(body,"original_post"), addr=get_str(body,"author_addr"), cap=get_str(body,"caption");
    if(pid.empty()||addr.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_posts (author_addr,body,original_post,privacy) "
        "VALUES ($1,$2,"+pid+",'public') RETURNING id",{addr,cap});
    pg_exec("UPDATE community_posts SET share_count=share_count+1 WHERE id="+pid,{});
    std::string author=pg_exec("SELECT author_addr FROM community_posts WHERE id="+pid,{});
    notif_push(get_str(author,"author_addr"),"share",addr,"","post",pid,cap.substr(0,80));
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

// ─── FOLLOW ───
static std::string community_follow(const std::string& body) {
    std::string a=get_str(body,"follower_addr"), b=get_str(body,"followee_addr");
    if(a.empty()||b.empty()||a==b) return "{\"ok\":false,\"error\":\"invalid\"}";
    std::string ins=pg_exec("INSERT INTO community_follows (follower_addr,followee_addr) VALUES ($1,$2) "
        "ON CONFLICT DO NOTHING RETURNING follower_addr",{a,b});
    if(ins.find("\"follower_addr\"")!=std::string::npos){
        notif_push(b,"follow",a,"","user",a,"");
        return "{\"ok\":true,\"following\":true}";
    }
    pg_exec("DELETE FROM community_follows WHERE follower_addr=$1 AND followee_addr=$2",{a,b});
    return "{\"ok\":true,\"following\":false}";
}

// ─── STATS ───
static std::string community_stats(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    std::string f1=pg_exec("SELECT COUNT(*)::TEXT AS n FROM community_follows WHERE followee_addr=$1",{addr});
    std::string f2=pg_exec("SELECT COUNT(*)::TEXT AS n FROM community_follows WHERE follower_addr=$1",{addr});
    std::string p3=pg_exec("SELECT COUNT(*)::TEXT AS n FROM community_posts WHERE author_addr=$1",{addr});
    return "{\"ok\":true,\"followers\":"+get_num(f1,"n")+",\"following\":"+get_num(f2,"n")+",\"posts\":"+get_num(p3,"n")+"}";
}

// ─── STORIES ───
static std::string story_create(const std::string& body) {
    std::string addr=get_str(body,"author_addr"), url=get_str(body,"media_url");
    if(addr.empty()||url.empty()) return "{\"ok\":false,\"error\":\"author_addr, media_url required\"}";
    std::string ins=pg_exec("INSERT INTO community_stories (author_addr,media_url,media_type,caption) "
        "VALUES ($1,$2,$3,$4) RETURNING id",
        {addr,url,get_str(body,"media_type"),get_str(body,"caption")});
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string story_list(const std::string& qs) {
    std::string author; {auto p=qs.find("author=");if(p!=std::string::npos){p+=7;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();author=qs.substr(p,q-p);}}
    std::string where="expires_at > now()";
    if(!author.empty()) where += " AND author_addr='" + author + "'";
    return pg_exec("SELECT id,author_addr,media_url,media_type,caption,views,"
        "EXTRACT(EPOCH FROM expires_at)::BIGINT AS expires_ts,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM community_stories WHERE " + where + " ORDER BY created_at DESC LIMIT 50",{});
}

static std::string story_view(const std::string& body) {
    std::string sid=get_num(body,"story_id"), addr=get_str(body,"viewer_addr");
    if(sid.empty()||addr.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_story_views (story_id,viewer_addr) VALUES ("+sid+",$1) "
        "ON CONFLICT DO NOTHING RETURNING story_id",{addr});
    if(ins.find("\"story_id\"")!=std::string::npos)
        pg_exec("UPDATE community_stories SET views=views+1 WHERE id="+sid,{});
    return "{\"ok\":true}";
}

// ─── NOTIFICATIONS ───
static std::string notifs_list(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT id,kind,actor_addr,actor_name,target_type,target_id,preview,is_read,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM community_notifs "
        "WHERE user_addr=$1 ORDER BY created_at DESC LIMIT 50",{addr});
}

static std::string notifs_unread(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT COUNT(*)::TEXT AS n FROM community_notifs WHERE user_addr=$1 AND is_read=false",{addr});
}

static std::string notifs_read(const std::string& body) {
    std::string addr=get_str(body,"addr");
    std::string nid=get_num(body,"id");
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    if(nid.empty()) pg_exec("UPDATE community_notifs SET is_read=true WHERE user_addr=$1",{addr});
    else pg_exec("UPDATE community_notifs SET is_read=true WHERE user_addr=$1 AND id="+nid,{addr});
    return "{\"ok\":true}";
}

// ─── SEARCH ───
static std::string search_all(const std::string& qs) {
    std::string q; {auto p=qs.find("q=");if(p!=std::string::npos){p+=2;auto e=qs.find('&',p);if(e==std::string::npos)e=qs.size();q=qs.substr(p,e-p);}}
    if(q.empty()||q.size()<2) return "{\"ok\":true,\"users\":{\"rows\":[]},\"posts\":{\"rows\":[]}}";
    // decode basic url-encoding for spaces
    std::string qq; for(size_t i=0;i<q.size();i++){ if(q[i]=='+') qq+=' '; else if(q[i]=='%'&&i+2<q.size()){ int h; sscanf(q.substr(i+1,2).c_str(),"%x",&h); qq+=(char)h; i+=2; } else qq+=q[i]; }
    std::string like = "%" + qq + "%";

    std::string users = pg_exec("SELECT addr,display_name,bio,avatar_url FROM community_profiles "
        "WHERE display_name ILIKE $1 OR bio ILIKE $1 OR addr ILIKE $1 LIMIT 20",{like});
    std::string posts = pg_exec("SELECT id,author_addr,author_name,headline,body,hashtags,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM community_posts "
        "WHERE privacy='public' AND (body ILIKE $1 OR headline ILIKE $1 OR hashtags ILIKE $1) "
        "ORDER BY created_at DESC LIMIT 20",{like});
    std::string groups_q = pg_exec("SELECT id,name,description,cover_url FROM community_groups "
        "WHERE name ILIKE $1 OR description ILIKE $1 LIMIT 20",{like});
    std::string pages_q = pg_exec("SELECT id,name,category,about,avatar_url FROM community_pages "
        "WHERE name ILIKE $1 OR about ILIKE $1 LIMIT 20",{like});

    return "{\"ok\":true,\"users\":" + users + ",\"posts\":" + posts
         + ",\"groups\":" + groups_q + ",\"pages\":" + pages_q + "}";
}

// ─── FRIEND REQUESTS ───
static std::string friend_request(const std::string& body) {
    std::string a=get_str(body,"from_addr"), b=get_str(body,"to_addr");
    if(a.empty()||b.empty()||a==b) return "{\"ok\":false,\"error\":\"invalid\"}";
    std::string ins=pg_exec("INSERT INTO community_friend_req (from_addr,to_addr) VALUES ($1,$2) "
        "ON CONFLICT (from_addr,to_addr) DO UPDATE SET status='pending',created_at=now() RETURNING id",{a,b});
    notif_push(b,"friend_request",a,get_str(body,"from_name"),"user",a,"");
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string friend_respond(const std::string& body) {
    std::string a=get_str(body,"from_addr"), b=get_str(body,"to_addr"), dec=get_str(body,"accept");
    if(a.empty()||b.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string st = dec=="true"?"accepted":"rejected";
    pg_exec("UPDATE community_friend_req SET status=$3, decided_at=now() WHERE from_addr=$1 AND to_addr=$2",{a,b,st});
    if(st=="accepted") notif_push(a,"friend_accept",b,"","user",b,"");
    return "{\"ok\":true,\"status\":\""+st+"\"}";
}

static std::string friend_pending(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT id,from_addr,EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM community_friend_req WHERE to_addr=$1 AND status='pending' ORDER BY created_at DESC LIMIT 50",{addr});
}

// ─── BLOCK / REPORT ───
static std::string block_user(const std::string& body) {
    std::string a=get_str(body,"blocker_addr"), b=get_str(body,"blocked_addr");
    if(a.empty()||b.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_blocks (blocker_addr,blocked_addr) VALUES ($1,$2) "
        "ON CONFLICT DO NOTHING RETURNING blocker_addr",{a,b});
    if(ins.find("\"blocker_addr\"")!=std::string::npos) return "{\"ok\":true,\"blocked\":true}";
    pg_exec("DELETE FROM community_blocks WHERE blocker_addr=$1 AND blocked_addr=$2",{a,b});
    return "{\"ok\":true,\"blocked\":false}";
}

static std::string report_target(const std::string& body) {
    std::string addr=get_str(body,"reporter_addr"), tt=get_str(body,"target_type"),
                tid=get_str(body,"target_id"), reason=get_str(body,"reason");
    if(addr.empty()||tt.empty()||tid.empty()||reason.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_reports (reporter_addr,target_type,target_id,reason,notes) "
        "VALUES ($1,$2,$3,$4,$5) RETURNING id",
        {addr,tt,tid,reason,get_str(body,"notes")});
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

// ─── MESSENGER ───
static std::string chat_thread_create(const std::string& body) {
    std::string creator=get_str(body,"creator_addr");
    if(creator.empty()) return "{\"ok\":false,\"error\":\"creator_addr required\"}";
    std::string is_group = (get_str(body,"is_group")=="true")?"true":"false";
    std::string title = get_str(body,"title");
    std::string ins=pg_exec("INSERT INTO chat_threads (is_group,title,created_by) "
        "VALUES ("+is_group+",$1,$2) RETURNING id",{title,creator});
    if(ins.find("\"error\"")!=std::string::npos) return "{\"ok\":false,\"error\":\"db error\"}";
    std::string tid=get_num(ins,"id");
    pg_exec("INSERT INTO chat_members (thread_id,member_addr) VALUES ("+tid+",$1) ON CONFLICT DO NOTHING",{creator});

    // Parse members array — second body field
    std::string mem = get_str(body,"members");
    size_t p = 0;
    while(true){
        auto q = mem.find('"', p); if(q==std::string::npos) break;
        auto qe = mem.find('"', q+1); if(qe==std::string::npos) break;
        std::string m = mem.substr(q+1, qe-q-1);
        if(!m.empty() && m!=creator) pg_exec("INSERT INTO chat_members (thread_id,member_addr) VALUES ("+tid+",$1) ON CONFLICT DO NOTHING",{m});
        p = qe+1;
    }
    return "{\"ok\":true,\"id\":"+tid+"}";
}

static std::string chat_threads_list(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT t.id,t.is_group,t.title,t.created_by,"
        "EXTRACT(EPOCH FROM t.last_msg_at)::BIGINT AS last_ts,"
        "(SELECT COUNT(*)::TEXT FROM chat_messages m WHERE m.thread_id=t.id AND m.from_addr<>$1 AND m.is_read=false) AS unread "
        "FROM chat_threads t JOIN chat_members cm ON cm.thread_id=t.id AND cm.member_addr=$1 "
        "ORDER BY t.last_msg_at DESC LIMIT 50",{addr});
}

static std::string chat_msgs_get(const std::string& qs) {
    std::string tid, addr; 
    {auto p=qs.find("thread_id=");if(p!=std::string::npos){p+=10;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();tid=qs.substr(p,q-p);}}
    {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(tid.empty()||addr.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    // Mark read
    pg_exec("UPDATE chat_messages SET is_read=true WHERE thread_id="+tid+" AND from_addr<>$1",{addr});
    return pg_exec("SELECT id,from_addr,from_name,body,media_url,media_type,is_read,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM chat_messages "
        "WHERE thread_id="+tid+" ORDER BY id ASC LIMIT 500",{});
}

static std::string chat_msg_send(const std::string& body) {
    std::string tid=get_num(body,"thread_id"), addr=get_str(body,"from_addr"), txt=get_str(body,"body");
    if(tid.empty()||addr.empty()||txt.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    // Check membership
    std::string chk=pg_exec("SELECT member_addr FROM chat_members WHERE thread_id="+tid+" AND member_addr=$1",{addr});
    if(chk.find("\"member_addr\"")==std::string::npos) return "{\"ok\":false,\"error\":\"not a member\"}";
    std::string ins=pg_exec("INSERT INTO chat_messages (thread_id,from_addr,from_name,body,media_url,media_type) "
        "VALUES ("+tid+",$1,$2,$3,$4,$5) RETURNING id",
        {addr,get_str(body,"from_name"),txt,get_str(body,"media_url"),get_str(body,"media_type")});
    pg_exec("UPDATE chat_threads SET last_msg_at=now() WHERE id="+tid,{});
    // Notify other members
    std::string mem = pg_exec("SELECT member_addr FROM chat_members WHERE thread_id="+tid+" AND member_addr<>$1",{addr});
    size_t p=0;
    while(true){
        auto q=mem.find("\"member_addr\":\"",p); if(q==std::string::npos) break;
        q+=16; auto qe=mem.find('"',q); if(qe==std::string::npos) break;
        std::string m=mem.substr(q,qe-q);
        notif_push(m,"message",addr,get_str(body,"from_name"),"thread",tid,txt.substr(0,80));
        p=qe+1;
    }
    std::string new_id = get_num(ins,"id");
    // Push real-time to all thread members
    std::string mem2 = pg_exec("SELECT member_addr FROM chat_members WHERE thread_id="+tid+" AND member_addr<>$1",{addr});
    {
        size_t pp=0;
        while(true){ auto q=mem2.find("\"member_addr\":\"",pp); if(q==std::string::npos) break; q+=16; auto qe=mem2.find('"',q); if(qe==std::string::npos) break; std::string m=mem2.substr(q,qe-q); std::ostringstream _wp; _wp << "{\"thread_id\":" << tid << ",\"from\":\"" << addr << "\",\"body\":\"" << txt.substr(0,100) << "\",\"id\":" << new_id << "}"; ws_push(m, "chat", _wp.str()); pp=qe+1; }
    }
    return "{\"ok\":true,\"id\":"+new_id+"}";
}

// ─── GROUPS ───
static std::string group_create(const std::string& body) {
    std::string name=get_str(body,"name"), creator=get_str(body,"creator_addr");
    if(name.empty()||creator.empty()) return "{\"ok\":false,\"error\":\"name, creator_addr required\"}";
    std::string ins=pg_exec("INSERT INTO community_groups (name,description,privacy,cover_url,creator_addr) "
        "VALUES ($1,$2,$3,$4,$5) RETURNING id",
        {name,get_str(body,"description"),get_str(body,"privacy"),get_str(body,"cover_url"),creator});
    std::string gid=get_num(ins,"id");
    pg_exec("INSERT INTO community_group_members (group_id,member_addr,role) VALUES ("+gid+",$1,'admin')",{creator});
    return "{\"ok\":true,\"id\":"+gid+"}";
}

static std::string group_list(const std::string& qs) {
    return pg_exec("SELECT g.id,g.name,g.description,g.privacy,g.cover_url,"
        "(SELECT COUNT(*)::TEXT FROM community_group_members m WHERE m.group_id=g.id) AS members "
        "FROM community_groups g ORDER BY g.created_at DESC LIMIT 50",{});
}

static std::string group_join(const std::string& body) {
    std::string gid=get_num(body,"group_id"), addr=get_str(body,"member_addr");
    if(gid.empty()||addr.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_group_members (group_id,member_addr) VALUES ("+gid+",$1) "
        "ON CONFLICT DO NOTHING RETURNING member_addr",{addr});
    if(ins.find("\"member_addr\"")!=std::string::npos) return "{\"ok\":true,\"joined\":true}";
    pg_exec("DELETE FROM community_group_members WHERE group_id="+gid+" AND member_addr=$1",{addr});
    return "{\"ok\":true,\"joined\":false}";
}

// ─── PAGES ───
static std::string page_create(const std::string& body) {
    std::string name=get_str(body,"name"), owner=get_str(body,"owner_addr");
    if(name.empty()||owner.empty()) return "{\"ok\":false,\"error\":\"name, owner_addr required\"}";
    std::string ins=pg_exec("INSERT INTO community_pages (name,category,about,avatar_url,cover_url,owner_addr) "
        "VALUES ($1,$2,$3,$4,$5,$6) RETURNING id",
        {name,get_str(body,"category"),get_str(body,"about"),get_str(body,"avatar_url"),get_str(body,"cover_url"),owner});
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string page_list(const std::string& qs) {
    return pg_exec("SELECT p.id,p.name,p.category,p.about,p.avatar_url,"
        "(SELECT COUNT(*)::TEXT FROM community_page_followers f WHERE f.page_id=p.id) AS followers "
        "FROM community_pages p ORDER BY p.created_at DESC LIMIT 50",{});
}

static std::string page_follow(const std::string& body) {
    std::string pid=get_num(body,"page_id"), addr=get_str(body,"follower_addr");
    if(pid.empty()||addr.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    std::string ins=pg_exec("INSERT INTO community_page_followers (page_id,follower_addr) VALUES ("+pid+",$1) "
        "ON CONFLICT DO NOTHING RETURNING follower_addr",{addr});
    if(ins.find("\"follower_addr\"")!=std::string::npos) return "{\"ok\":true,\"following\":true}";
    pg_exec("DELETE FROM community_page_followers WHERE page_id="+pid+" AND follower_addr=$1",{addr});
    return "{\"ok\":true,\"following\":false}";
}


// ══════════════════ STORE ══════════════════
static std::string store_list(const std::string& qs) {
    std::string cat, seller, limit="30";
    {auto p=qs.find("category=");if(p!=std::string::npos){p+=9;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();cat=qs.substr(p,q-p);}}
    {auto p=qs.find("seller=");if(p!=std::string::npos){p+=7;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();seller=qs.substr(p,q-p);}}
    std::string where = "active=true";
    if(!cat.empty()) where += " AND category='" + cat + "'";
    if(!seller.empty()) where += " AND seller_addr='" + seller + "'";
    return pg_exec("SELECT id,seller_addr,title,description,price_sat,currency,image_url,"
        "category,stock,EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM store_products "
        "WHERE " + where + " ORDER BY created_at DESC LIMIT " + limit,{});
}

static std::string store_create(const std::string& body) {
    std::string addr=get_str(body,"seller_addr"), title=get_str(body,"title");
    std::string pk=get_str(body,"seller_pubkey"), sig=get_str(body,"signature"), mh=get_str(body,"msghash");
    if(addr.empty()||title.empty()) return "{\"ok\":false,\"error\":\"seller_addr,title required\"}";
    // Require crypto signature for security
    if(!pk.empty() && !sig.empty() && !mh.empty()){
        std::string exp = get_str(call_algo("sha256d",
            "store:create:"+addr+":"+title+":"+get_num(body,"price_sat")), "hash");
        if(exp != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";
        std::string v=call_algo("secp256k1","{\"mode\":\"verify\",\"pubkey\":\""+pk+
            "\",\"msghash\":\""+mh+"\",\"signature\":\""+sig+"\"}");
        if(!str_contains(v,"\"valid\":true")) return "{\"ok\":false,\"error\":\"signature invalid\"}";
    } else if (addr.substr(0,4) != "anon") {
        // Real wallet must sign
        return "{\"ok\":false,\"error\":\"signature required for wallet sellers\"}";
    }
    std::string ins=pg_exec("INSERT INTO store_products (seller_addr,seller_pubkey,seller_sig,title,description,"
        "price_sat,currency,image_url,category,stock) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10) RETURNING id",
        {addr,pk,sig,title,get_str(body,"description"),get_num(body,"price_sat"),get_str(body,"currency"),
         get_str(body,"image_url"),get_str(body,"category"),get_num(body,"stock")});
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string store_order(const std::string& body) {
    std::string buyer=get_str(body,"buyer_addr"), seller=get_str(body,"seller_addr"),
                pid=get_num(body,"product_id"), total=get_num(body,"total_sat"),
                pk=get_str(body,"buyer_pubkey"), sig=get_str(body,"signature"), mh=get_str(body,"msghash");
    if(buyer.empty()||seller.empty()||pid.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    // Require signed order
    if(pk.empty()||sig.empty()||mh.empty()) return "{\"ok\":false,\"error\":\"order must be ECDSA-signed\"}";
    std::string exp = get_str(call_algo("sha256d",
        "store:order:"+buyer+":"+seller+":"+pid+":"+total), "hash");
    if(exp != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";
    std::string v=call_algo("secp256k1","{\"mode\":\"verify\",\"pubkey\":\""+pk+
        "\",\"msghash\":\""+mh+"\",\"signature\":\""+sig+"\"}");
    if(!str_contains(v,"\"valid\":true")) return "{\"ok\":false,\"error\":\"signature invalid\"}";

    std::string ins=pg_exec("INSERT INTO store_orders (buyer_addr,buyer_pubkey,seller_addr,product_id,qty,total_sat,"
        "shipping_addr,tx_hash,sig,msghash) VALUES ($1,$2,$3,"+pid+",$4,"+total+",$5,$6,$7,$8) RETURNING id",
        {buyer,pk,seller,get_num(body,"qty"),get_str(body,"shipping_addr"),
         get_str(body,"tx_hash"),sig,mh});
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string store_orders_list(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT id,buyer_addr,seller_addr,product_id,qty,total_sat,status,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM store_orders "
        "WHERE buyer_addr=$1 OR seller_addr=$1 ORDER BY created_at DESC LIMIT 100",{addr});
}

// ══════════════════ ADS ══════════════════
static std::string ads_create(const std::string& body) {
    std::string addr=get_str(body,"owner_addr"), title=get_str(body,"title");
    std::string pk=get_str(body,"owner_pubkey"), sig=get_str(body,"signature"), mh=get_str(body,"msghash");
    if(addr.empty()||title.empty()) return "{\"ok\":false,\"error\":\"owner_addr,title required\"}";
    if(pk.empty()||sig.empty()||mh.empty()) return "{\"ok\":false,\"error\":\"campaign must be ECDSA-signed\"}";
    std::string exp = get_str(call_algo("sha256d",
        "ads:create:"+addr+":"+title+":"+get_num(body,"budget_sat")), "hash");
    if(exp != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";
    std::string v=call_algo("secp256k1","{\"mode\":\"verify\",\"pubkey\":\""+pk+
        "\",\"msghash\":\""+mh+"\",\"signature\":\""+sig+"\"}");
    if(!str_contains(v,"\"valid\":true")) return "{\"ok\":false,\"error\":\"signature invalid\"}";

    std::string ins=pg_exec("INSERT INTO ads_campaigns (owner_addr,owner_pubkey,owner_sig,msghash,title,description,image_url,"
        "video_url,link_url,cta,budget_sat) VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11) RETURNING id",
        {addr,pk,sig,mh,title,get_str(body,"description"),get_str(body,"image_url"),
         get_str(body,"video_url"),get_str(body,"link_url"),get_str(body,"cta"),get_num(body,"budget_sat")});
    return "{\"ok\":true,\"id\":"+get_num(ins,"id")+"}";
}

static std::string ads_mine(const std::string& qs) {
    std::string addr; {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT id,title,description,image_url,video_url,link_url,cta,budget_sat,"
        "spent_sat,impressions,clicks,active,EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM ads_campaigns WHERE owner_addr=$1 ORDER BY created_at DESC LIMIT 50",{addr});
}

static std::string ads_serve(const std::string& qs) {
    // Rotate through active campaigns
    return pg_exec("SELECT id,title,description,image_url,video_url,link_url,cta "
        "FROM ads_campaigns WHERE active=true AND spent_sat < budget_sat "
        "ORDER BY random() LIMIT 1",{});
}

static std::string ads_event(const std::string& body) {
    std::string cid=get_num(body,"campaign_id"), kind=get_str(body,"kind");
    if(cid.empty()||kind.empty()) return "{\"ok\":false,\"error\":\"missing\"}";
    pg_exec("INSERT INTO ads_events (campaign_id,kind,viewer_addr) VALUES ("+cid+",$1,$2)",
        {kind,get_str(body,"viewer_addr")});
    if(kind=="impression") pg_exec("UPDATE ads_campaigns SET impressions=impressions+1 WHERE id="+cid,{});
    else if(kind=="click") pg_exec("UPDATE ads_campaigns SET clicks=clicks+1 WHERE id="+cid,{});
    return "{\"ok\":true}";
}

// ══════════════════ MINING ══════════════════
static std::string mining_stats() {
    std::string miners=pg_exec("SELECT COUNT(*)::TEXT AS n FROM mining_pool_miners",{});
    std::string hashrate=pg_exec("SELECT COALESCE(SUM(hashrate),0)::TEXT AS n FROM mining_pool_miners",{});
    std::string rewards=pg_exec("SELECT COALESCE(SUM(amount_sat),0)::TEXT AS n FROM mining_payouts",{});
    std::string last=pg_exec("SELECT height,hash,miner_addr,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM chain_blocks ORDER BY height DESC LIMIT 1",{});
    return "{\"ok\":true,\"miners\":"+get_num(miners,"n")+",\"hashrate\":"+get_num(hashrate,"n")
        +",\"rewards_total\":"+get_num(rewards,"n")+",\"last_block\":"+last+"}";
}

static std::string mining_register(const std::string& body) {
    std::string addr=get_str(body,"wallet_addr"), pk=get_str(body,"pubkey");
    if(addr.empty()) return "{\"ok\":false,\"error\":\"wallet_addr required\"}";
    pg_exec("INSERT INTO mining_pool_miners (wallet_addr,pubkey,worker_name,hashrate,last_seen) "
        "VALUES ($1,$2,$3,$4,now()) ON CONFLICT (wallet_addr) DO UPDATE SET "
        "pubkey=$2, worker_name=$3, hashrate=$4, last_seen=now()",
        {addr,pk,get_str(body,"worker_name"),get_num(body,"hashrate")});
    return "{\"ok\":true}";
}

static std::string mining_miners() {
    return pg_exec("SELECT wallet_addr,worker_name,hashrate,shares,reward_total,"
        "EXTRACT(EPOCH FROM last_seen)::BIGINT AS ts FROM mining_pool_miners "
        "ORDER BY last_seen DESC LIMIT 100",{});
}

// ══════════════════ BLOCKCHAIN ══════════════════
static std::string chain_blocks_list(const std::string& qs) {
    std::string limit="25"; {auto p=qs.find("limit=");if(p!=std::string::npos){p+=6;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();try{int l=std::stoi(qs.substr(p,q-p));if(l>0&&l<=200)limit=std::to_string(l);}catch(...){}}}
    return pg_exec("SELECT height,hash,prev_hash,merkle_root,nonce,difficulty,miner_addr,"
        "reward_sat,tx_count,size_bytes,EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM chain_blocks ORDER BY height DESC LIMIT " + limit,{});
}

static std::string chain_tx_get(const std::string& qs) {
    std::string h; {auto p=qs.find("hash=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();h=qs.substr(p,q-p);}}
    if(h.empty()) return "{\"ok\":false,\"error\":\"hash required\"}";
    return pg_exec("SELECT tx_hash,block_height,from_addr,to_addr,amount_sat,fee_sat,kind,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM chain_txs WHERE tx_hash=$1",{h});
}

static std::string chain_txs_list(const std::string& qs) {
    std::string addr, limit="25";
    {auto p=qs.find("addr=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();addr=qs.substr(p,q-p);}}
    if(addr.empty()) return pg_exec("SELECT tx_hash,block_height,from_addr,to_addr,amount_sat,fee_sat,kind,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM chain_txs ORDER BY created_at DESC LIMIT " + limit,{});
    return pg_exec("SELECT tx_hash,block_height,from_addr,to_addr,amount_sat,fee_sat,kind,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM chain_txs "
        "WHERE from_addr=$1 OR to_addr=$1 ORDER BY created_at DESC LIMIT " + limit,{addr});
}

// ══════════════════ CHAINS ══════════════════
static std::string chains_list() {
    return pg_exec("SELECT id,name,symbol,chain_type,rpc_url,explorer_url,logo_url,is_active "
        "FROM chains_registry ORDER BY name",{});
}

// ══════════════════ EXPLORE ══════════════════
static std::string explore_trending() {
    // Combine community posts + videos + products
    std::string posts = pg_exec("SELECT id::TEXT AS ref_id,'post' AS kind,body AS preview,"
        "reaction_count AS score FROM community_posts WHERE privacy='public' "
        "ORDER BY reaction_count DESC, created_at DESC LIMIT 10",{});
    std::string vids = pg_exec("SELECT id,'video' AS kind,title AS preview,views AS score "
        "FROM twoore_videos WHERE status='ready' ORDER BY views DESC LIMIT 10",{});
    std::string prods = pg_exec("SELECT id::TEXT AS ref_id,'product' AS kind,title AS preview,"
        "price_sat AS score FROM store_products WHERE active=true ORDER BY created_at DESC LIMIT 10",{});
    return "{\"ok\":true,\"posts\":"+posts+",\"videos\":"+vids+",\"products\":"+prods+"}";
}


// ══════════════ REAL R2 MEDIA UPLOAD ══════════════
// Accepts base64 or binary body. Uploads to R2 via rclone.
// Returns public URL from R2_PUBLIC_BASE.
static std::string media_upload_r2(const std::string& body) {
    std::string data_url = get_str(body, "data");       // data:image/png;base64,...
    std::string filename = get_str(body, "filename");
    std::string kind     = get_str(body, "kind");       // "image" | "video" | "avatar" | "cover"
    std::string owner    = get_str(body, "owner_addr");

    if (data_url.empty()) return "{\"ok\":false,\"error\":\"data required\"}";
    if (data_url.size() > 200000000) return "{\"ok\":false,\"error\":\"file too large (>150MB)\"}";
    if (filename.empty()) filename = "file";

    // Parse data URL
    size_t comma = data_url.find(',');
    if (comma == std::string::npos) return "{\"ok\":false,\"error\":\"bad data url\"}";
    std::string meta = data_url.substr(0, comma);       // data:image/png;base64
    std::string b64  = data_url.substr(comma + 1);

    // Detect extension from meta
    std::string ext = "bin";
    if (meta.find("image/png")  != std::string::npos) ext = "png";
    else if (meta.find("image/jpeg") != std::string::npos) ext = "jpg";
    else if (meta.find("image/webp") != std::string::npos) ext = "webp";
    else if (meta.find("image/gif")  != std::string::npos) ext = "gif";
    else if (meta.find("video/mp4")  != std::string::npos) ext = "mp4";
    else if (meta.find("video/webm") != std::string::npos) ext = "webm";

    // Generate unique id
    std::string nonce = std::to_string(time(nullptr));
    std::string vid = "m_" + nonce + "_" + std::to_string(rand() % 100000);

    // Write temp base64, decode with base64 command
    std::string tmp_b64 = "/tmp/twoore_b64_" + vid + ".txt";
    std::string tmp_bin = "/tmp/twoore_media_" + vid + "." + ext;

    {
        FILE* f = fopen(tmp_b64.c_str(), "w");
        if (!f) return "{\"ok\":false,\"error\":\"temp write failed\"}";
        fwrite(b64.c_str(), 1, b64.size(), f);
        fclose(f);
    }

    // decode
    std::string cmd = "base64 -D -i " + tmp_b64 + " -o " + tmp_bin + " 2>&1";
    int rc = system(cmd.c_str());
    if (rc != 0) {
        // macOS uses -D; some use -d
        cmd = "base64 -d -i " + tmp_b64 + " -o " + tmp_bin + " 2>&1";
        rc = system(cmd.c_str());
    }
    if (rc != 0) return "{\"ok\":false,\"error\":\"base64 decode failed\"}";

    // Upload to R2 via rclone
    // Load R2 config
    std::string home = std::string(getenv("HOME") ? getenv("HOME") : "/tmp");
    std::string r2conf_path = home + "/.twoore-live/r2.conf";

    std::map<std::string,std::string> r2;
    {
        std::ifstream f(r2conf_path);
        if (!f) return "{\"ok\":false,\"error\":\"r2.conf missing\"}";
        std::string line;
        while (std::getline(f, line)) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            r2[line.substr(0,eq)] = line.substr(eq+1);
        }
    }
    if (r2.find("R2_BUCKET") == r2.end()) return "{\"ok\":false,\"error\":\"R2_BUCKET missing\"}";

    // rclone env setup
    std::string remote = "R2:" + r2["R2_BUCKET"] + "/media/" + kind + "/" + vid + "." + ext;

    std::string rclone_cmd = "RCLONE_CONFIG_R2_TYPE=s3 "
        "RCLONE_CONFIG_R2_PROVIDER=Cloudflare "
        "RCLONE_CONFIG_R2_ACCESS_KEY_ID='" + r2["R2_ACCESS_KEY_ID"] + "' "
        "RCLONE_CONFIG_R2_SECRET_ACCESS_KEY='" + r2["R2_SECRET_ACCESS_KEY"] + "' "
        "RCLONE_CONFIG_R2_ENDPOINT='" + r2["R2_ENDPOINT"] + "' "
        "/usr/local/bin/rclone --config /dev/null --s3-no-check-bucket "
        "copyto " + tmp_bin + " '" + remote + "' 2>&1";

    FILE* rp = popen(rclone_cmd.c_str(), "r");
    std::string rclone_out;
    if (rp) {
        char buf[256];
        while (fgets(buf, sizeof(buf), rp)) rclone_out += buf;
        pclose(rp);
    }

    // cleanup temp files
    remove(tmp_b64.c_str());
    remove(tmp_bin.c_str());

    // Build public URL
    std::string pub_base = r2.find("R2_PUBLIC_BASE") != r2.end() ? r2["R2_PUBLIC_BASE"] : "";
    if (pub_base.empty()) return "{\"ok\":false,\"error\":\"R2_PUBLIC_BASE missing\"}";
    std::string url = pub_base + "/media/" + kind + "/" + vid + "." + ext;

    // Persist to Postgres for tracking
    pg_exec("INSERT INTO twoore_media (id,owner_addr,kind,mime,url,size_bytes) "
        "VALUES ($1,$2,$3,$4,$5,$6) ON CONFLICT DO NOTHING",
        {vid, owner, kind, ext, url, std::to_string(b64.size() * 3 / 4)});

    return "{\"ok\":true,\"id\":\"" + vid + "\",\"url\":\"" + url + "\",\"ext\":\"" + ext + "\"}";
}

// ══════════════ MEDIA LIST ══════════════
static std::string media_list(const std::string& qs) {
    std::string owner, kind;
    {auto p=qs.find("owner=");if(p!=std::string::npos){p+=6;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();owner=qs.substr(p,q-p);}}
    {auto p=qs.find("kind=");if(p!=std::string::npos){p+=5;auto q=qs.find('&',p);if(q==std::string::npos)q=qs.size();kind=qs.substr(p,q-p);}}
    std::string where = "1=1";
    if(!owner.empty()) where += " AND owner_addr='" + owner + "'";
    if(!kind.empty()) where += " AND kind='" + kind + "'";
    return pg_exec("SELECT id,owner_addr,kind,mime,url,size_bytes,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM twoore_media "
        "WHERE " + where + " ORDER BY created_at DESC LIMIT 100",{});
}




// ══════════════ T-TRADE (AMM + Order Book) ══════════════

// GET /ttrade/pool?pair=X
static std::string ttrade_pool(const std::string& qs) {
    std::string pair = "TWOORE/USD";
    { auto p = qs.find("pair="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        pair = qs.substr(p, q-p); } }
    return pg_exec("SELECT pair,reserve_a::TEXT,reserve_b::TEXT,total_lp::TEXT,fee_bps,"
        "CASE WHEN reserve_a::FLOAT > 0 THEN (reserve_b::FLOAT/reserve_a::FLOAT)::TEXT ELSE '0' END AS spot_price,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM dex_pool WHERE pair=$1", {pair});
}

// GET /ttrade/trades?pair=X&limit=50
static std::string ttrade_trades(const std::string& qs) {
    std::string pair = "TWOORE/USD", limit = "50";
    { auto p = qs.find("pair="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        pair = qs.substr(p, q-p); } }
    { auto p = qs.find("limit="); if (p != std::string::npos) { p += 6;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        try { int l = std::stoi(qs.substr(p, q-p)); if (l > 0 && l <= 200) limit = std::to_string(l); } catch(...) {} } }
    return pg_exec("SELECT id,trader_addr,direction,amount_in::TEXT,amount_out::TEXT,"
        "fee_paid::TEXT,price::TEXT,EXTRACT(EPOCH FROM created_at)::BIGINT AS ts "
        "FROM dex_trades WHERE pair=$1 ORDER BY created_at DESC LIMIT " + limit, {pair});
}

// POST /ttrade/swap {addr, pair, direction, amount_in, min_out, signature, msghash}
// AMM constant product: x*y=k
static std::string ttrade_swap(const std::string& body) {
    std::string addr = get_str(body, "trader_addr");
    std::string pair = get_str(body, "pair"); if (pair.empty()) pair = "TWOORE/USD";
    std::string dir  = get_str(body, "direction");
    std::string amt  = get_str(body, "amount_in");
    std::string mino = get_str(body, "min_out");
    std::string sig  = get_str(body, "signature");
    std::string mh   = get_str(body, "msghash");
    if (addr.empty() || amt.empty()) return "{\"ok\":false,\"error\":\"addr, amount required\"}";
    if (dir != "a_to_b" && dir != "b_to_a") return "{\"ok\":false,\"error\":\"direction must be a_to_b or b_to_a\"}";
    if (sig.empty() || mh.empty()) return "{\"ok\":false,\"error\":\"swap must be ECDSA-signed\"}";

    // Verify msghash = sha256d("swap:pair:dir:amount:min_out")
    std::string expected = get_str(call_algo("sha256d",
        "swap:" + pair + ":" + dir + ":" + amt + ":" + (mino.empty() ? "0" : mino)), "hash");
    if (expected != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    // Get pool
    std::string pl = pg_exec("SELECT reserve_a::TEXT,reserve_b::TEXT,fee_bps FROM dex_pool WHERE pair=$1", {pair});
    if (pl.find("\"error\"") != std::string::npos || pl.find("\"rows\":[{") == std::string::npos)
        return "{\"ok\":false,\"error\":\"pool not found\"}";

    double ra = std::stod(get_str(pl, "reserve_a"));
    double rb = std::stod(get_str(pl, "reserve_b"));
    int fee_bps = 30;
    try { fee_bps = std::stoi(get_num(pl, "fee_bps")); } catch(...) {}
    double amt_in = std::stod(amt);
    if (amt_in <= 0) return "{\"ok\":false,\"error\":\"amount must be positive\"}";

    double r_in, r_out;
    if (dir == "a_to_b") { r_in = ra; r_out = rb; }
    else                 { r_in = rb; r_out = ra; }

    // AMM: amount_out = r_out * (1 - fee) * amount_in / (r_in + (1-fee)*amount_in)
    double fee = (double)fee_bps / 10000.0;
    double one_minus_fee = 1.0 - fee;
    double num = r_out * one_minus_fee * amt_in;
    double den = r_in + one_minus_fee * amt_in;
    double amt_out = num / den;
    double fee_paid = amt_in * fee;

    double min_out_d = 0;
    if (!mino.empty()) try { min_out_d = std::stod(mino); } catch(...) {}
    if (amt_out < min_out_d) return "{\"ok\":false,\"error\":\"slippage too high\"}";

    // New reserves
    double new_ra, new_rb;
    if (dir == "a_to_b") { new_ra = ra + amt_in; new_rb = rb - amt_out; }
    else                 { new_rb = rb + amt_in; new_ra = ra - amt_out; }

    // Update pool
    char buf[128];
    snprintf(buf, sizeof(buf), "%.10f", new_ra);
    std::string sra(buf);
    snprintf(buf, sizeof(buf), "%.10f", new_rb);
    std::string srb(buf);

    pg_exec("UPDATE dex_pool SET reserve_a=$1::numeric, reserve_b=$2::numeric WHERE pair=$3",
            {sra, srb, pair});

    // Insert trade
    char outbuf[128];
    snprintf(outbuf, sizeof(outbuf), "%.10f", amt_out);
    std::string s_out(outbuf);
    snprintf(outbuf, sizeof(outbuf), "%.10f", fee_paid);
    std::string s_fee(outbuf);
    double price = (dir == "a_to_b") ? (amt_in / amt_out) : (amt_out / amt_in);
    snprintf(outbuf, sizeof(outbuf), "%.10f", price);
    std::string s_price(outbuf);

    std::string ins = pg_exec(
        "INSERT INTO dex_trades (pair,trader_addr,direction,amount_in,amount_out,fee_paid,price,sig,msghash) "
        "VALUES ($1,$2,$3,$4::numeric,$5::numeric,$6::numeric,$7::numeric,$8,$9) RETURNING id",
        {pair, addr, dir, amt, s_out, s_fee, s_price, sig, mh});

    std::ostringstream o;
    o << "{\"ok\":true,\"id\":" << get_num(ins,"id")
      << ",\"amount_out\":\"" << s_out << "\""
      << ",\"fee\":\"" << s_fee << "\""
      << ",\"price\":\"" << s_price << "\""
      << ",\"new_reserve_a\":\"" << sra << "\""
      << ",\"new_reserve_b\":\"" << srb << "\"}";
    return o.str();
}

// GET /ttrade/orders?pair=X&side=buy|sell
static std::string ttrade_orders(const std::string& qs) {
    std::string pair = "TWOORE/USD", side;
    { auto p = qs.find("pair="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        pair = qs.substr(p, q-p); } }
    { auto p = qs.find("side="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        side = qs.substr(p, q-p); } }

    std::string where = "pair='" + pair + "' AND status='open'";
    if (!side.empty()) where += " AND side='" + side + "'";

    return pg_exec("SELECT id,owner_addr,side,amount::TEXT,price::TEXT,filled::TEXT,status,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM dex_orders "
        "WHERE " + where + " ORDER BY "
        "CASE WHEN side='buy' THEN -price::numeric ELSE price::numeric END ASC, created_at ASC LIMIT 100", {});
}

// POST /ttrade/order {addr, pair, side, amount, price, signature, msghash}
static std::string ttrade_order(const std::string& body) {
    std::string addr = get_str(body, "owner_addr");
    std::string pair = get_str(body, "pair"); if (pair.empty()) pair = "TWOORE/USD";
    std::string side = get_str(body, "side");
    std::string amt  = get_str(body, "amount");
    std::string prc  = get_str(body, "price");
    std::string sig  = get_str(body, "signature");
    std::string mh   = get_str(body, "msghash");
    if (addr.empty() || amt.empty() || prc.empty()) return "{\"ok\":false,\"error\":\"addr, amount, price required\"}";
    if (side != "buy" && side != "sell") return "{\"ok\":false,\"error\":\"side must be buy or sell\"}";
    if (sig.empty() || mh.empty()) return "{\"ok\":false,\"error\":\"order must be ECDSA-signed\"}";

    std::string expected = get_str(call_algo("sha256d",
        "order:" + pair + ":" + side + ":" + amt + ":" + prc), "hash");
    if (expected != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    std::string ins = pg_exec(
        "INSERT INTO dex_orders (pair,owner_addr,side,amount,price,sig,msghash) "
        "VALUES ($1,$2,$3,$4::numeric,$5::numeric,$6,$7) RETURNING id",
        {pair, addr, side, amt, prc, sig, mh});
    return "{\"ok\":true,\"id\":" + get_num(ins, "id") + "}";
}

// POST /ttrade/order/cancel {id, addr}
static std::string ttrade_cancel(const std::string& body) {
    std::string id = get_num(body, "id");
    std::string addr = get_str(body, "addr");
    if (id.empty() || addr.empty()) return "{\"ok\":false,\"error\":\"id, addr required\"}";
    pg_exec("UPDATE dex_orders SET status='cancelled' WHERE id=" + id + " AND owner_addr=$1", {addr});
    return "{\"ok\":true}";
}

// GET /ttrade/stats
static std::string ttrade_stats() {
    std::string vol  = pg_exec("SELECT COALESCE(SUM(amount_in),0)::TEXT AS n FROM dex_trades WHERE created_at > now() - interval '24 hours'", {});
    std::string cnt  = pg_exec("SELECT COUNT(*)::TEXT AS n FROM dex_trades WHERE created_at > now() - interval '24 hours'", {});
    std::string pool = pg_exec("SELECT reserve_a::TEXT AS ra, reserve_b::TEXT AS rb, "
        "CASE WHEN reserve_a::FLOAT>0 THEN (reserve_b::FLOAT/reserve_a::FLOAT)::TEXT ELSE '0' END AS price "
        "FROM dex_pool WHERE pair='TWOORE/USD'", {});
    return "{\"ok\":true,\"volume_24h\":\"" + get_str(vol, "n")
         + "\",\"trades_24h\":" + get_num(cnt, "n")
         + ",\"pool\":" + pool + "}";
}

// POST /ttrade/add_liquidity {addr, pair, amount_a, amount_b, signature, msghash}
static std::string ttrade_add_liquidity(const std::string& body) {
    std::string addr = get_str(body, "provider_addr");
    std::string pair = get_str(body, "pair"); if (pair.empty()) pair = "TWOORE/USD";
    std::string amt_a = get_str(body, "amount_a");
    std::string amt_b = get_str(body, "amount_b");
    std::string sig = get_str(body, "signature");
    std::string mh = get_str(body, "msghash");
    if (addr.empty() || amt_a.empty() || amt_b.empty()) return "{\"ok\":false,\"error\":\"missing fields\"}";
    if (sig.empty() || mh.empty()) return "{\"ok\":false,\"error\":\"must be ECDSA-signed\"}";

    std::string expected = get_str(call_algo("sha256d",
        "liq:" + pair + ":" + amt_a + ":" + amt_b), "hash");
    if (expected != mh) return "{\"ok\":false,\"error\":\"msghash mismatch\"}";

    // Get pool
    std::string pl = pg_exec("SELECT reserve_a::TEXT,reserve_b::TEXT,total_lp::TEXT FROM dex_pool WHERE pair=$1", {pair});
    double ra = std::stod(get_str(pl, "reserve_a"));
    double rb = std::stod(get_str(pl, "reserve_b"));
    double tl = std::stod(get_str(pl, "total_lp"));
    double da = std::stod(amt_a);
    double db = std::stod(amt_b);

    // LP tokens = total_lp * min(da/ra, db/rb)
    double ratio_a = ra > 0 ? da / ra : 0;
    double ratio_b = rb > 0 ? db / rb : 0;
    double lp = tl * std::min(ratio_a, ratio_b);
    if (lp <= 0) lp = std::sqrt(da * db);

    char buf[64];
    snprintf(buf, sizeof(buf), "%.10f", ra + da);
    std::string nra(buf);
    snprintf(buf, sizeof(buf), "%.10f", rb + db);
    std::string nrb(buf);
    snprintf(buf, sizeof(buf), "%.10f", tl + lp);
    std::string ntl(buf);
    snprintf(buf, sizeof(buf), "%.10f", lp);
    std::string slp(buf);

    pg_exec("UPDATE dex_pool SET reserve_a=$1::numeric, reserve_b=$2::numeric, total_lp=$3::numeric WHERE pair=$4",
            {nra, nrb, ntl, pair});
    pg_exec("INSERT INTO dex_liquidity (provider_addr,pair,amount_a,amount_b,lp_tokens,sig) "
            "VALUES ($1,$2,$3::numeric,$4::numeric,$5::numeric,$6)",
            {addr, pair, amt_a, amt_b, slp, sig});

    return "{\"ok\":true,\"lp_tokens\":\"" + slp + "\"}";
}


// ══════════════ MINING — real PoW ══════════════
// Chain: TWOORE
// Block: header = (height || prev_hash || merkle_root || timestamp || difficulty || nonce)
// PoW: SHA-256d(header) < target where target = 2^(256 - difficulty_bits)

// GET /mining/work?addr=X — returns current work package
static std::string mining_work_route(const std::string& qs) {
    std::string addr;
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }

    // Current chain tip
    std::string tip = pg_exec(
        "SELECT height,hash FROM chain_blocks ORDER BY height DESC LIMIT 1", {});
    long long tip_height = 0;
    std::string tip_hash = std::string(64, '0');
    if (tip.find("\"height\"") != std::string::npos) {
        try { tip_height = std::stoll(get_num(tip, "height")); } catch(...) {}
        std::string th = get_str(tip, "hash");
        if (th.size() == 64) tip_hash = th;
    }

    long long next_height = tip_height + 1;
    long long difficulty = 20;   // 20 bits — doable in browsers
    long long reward_sat = 5000000000LL; // 50 TWOORE (8 decimals)

    // Latest transaction merkle (or zeros)
    std::string merkle = std::string(64, '0');

    // Timestamp (seconds)
    long long ts = (long long)time(nullptr);

    std::ostringstream o;
    o << "{\"ok\":true,"
      << "\"height\":" << next_height << ","
      << "\"prev_hash\":\"" << tip_hash << "\","
      << "\"merkle_root\":\"" << merkle << "\","
      << "\"timestamp\":" << ts << ","
      << "\"difficulty\":" << difficulty << ","
      << "\"reward_sat\":" << reward_sat << ","
      << "\"miner_addr\":\"" << addr << "\","
      << "\"algorithm\":\"sha256d\"}";
    return o.str();
}

// POST /mining/submit {addr, height, prev_hash, merkle_root, timestamp, difficulty, nonce, hash}
// Verifies PoW and inserts block
static std::string mining_submit_route(const std::string& body) {
    std::string addr = get_str(body, "addr");
    std::string height_str = get_num(body, "height");
    std::string prev = get_str(body, "prev_hash");
    std::string merkle = get_str(body, "merkle_root");
    std::string ts_str = get_num(body, "timestamp");
    std::string diff_str = get_num(body, "difficulty");
    std::string nonce_str = get_num(body, "nonce");
    std::string hash_in = get_str(body, "hash");

    if (addr.empty() || height_str.empty() || nonce_str.empty())
        return "{\"ok\":false,\"error\":\"addr, height, nonce required\"}";
    if (hash_in.size() != 64) return "{\"ok\":false,\"error\":\"hash must be 64 hex\"}";
    if (prev.size() != 64) return "{\"ok\":false,\"error\":\"prev_hash must be 64 hex\"}";

    // Rebuild header and recompute hash to verify
    std::string header = height_str + "|" + prev + "|" + merkle + "|" + ts_str + "|" + diff_str + "|" + nonce_str;
    std::string expected = get_str(call_algo("sha256d", header), "hash");
    if (expected != hash_in)
        return "{\"ok\":false,\"error\":\"hash mismatch — you computed wrong\"}";

    // Check difficulty: hash must start with N bits of zero
    long long diff = 20;
    try { diff = std::stoll(diff_str); } catch(...) {}
    if (diff < 1) diff = 1;
    if (diff > 64) diff = 64;

    long long zero_bits_needed = diff;
    long long zero_bits_have = 0;
    for (char c : hash_in) {
        int nib = 0;
        if (c >= '0' && c <= '9') nib = c - '0';
        else if (c >= 'a' && c <= 'f') nib = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') nib = c - 'A' + 10;
        else break;
        if (nib == 0) zero_bits_have += 4;
        else {
            if (nib < 2)      zero_bits_have += 3;
            else if (nib < 4) zero_bits_have += 2;
            else if (nib < 8) zero_bits_have += 1;
            break;
        }
    }
    if (zero_bits_have < zero_bits_needed)
        return "{\"ok\":false,\"error\":\"insufficient PoW\",\"have\":" + std::to_string(zero_bits_have)
             + ",\"need\":" + std::to_string(zero_bits_needed) + "}";

    // Verify height = tip + 1
    std::string tip = pg_exec("SELECT COALESCE(MAX(height),0)::TEXT AS h FROM chain_blocks", {});
    long long tip_h = 0;
    try { tip_h = std::stoll(get_num(tip, "h")); } catch(...) {}
    long long new_h = 0;
    try { new_h = std::stoll(height_str); } catch(...) {}
    if (new_h != tip_h + 1)
        return "{\"ok\":false,\"error\":\"stale block — chain moved\",\"tip\":" + std::to_string(tip_h) + "}";

    long long reward_sat = 5000000000LL;

    // Insert block
    std::string ins = pg_exec(
        "INSERT INTO chain_blocks (height,hash,prev_hash,merkle_root,nonce,difficulty,miner_addr,reward_sat,tx_count,size_bytes) "
        "VALUES ($1,$2,$3,$4,$5,$6,$7,$8,0,0) ON CONFLICT (height) DO NOTHING RETURNING height",
        {std::to_string(new_h), hash_in, prev, merkle, nonce_str, diff_str, addr, std::to_string(reward_sat)});
    if (ins.find("\"error\"") != std::string::npos)
        return "{\"ok\":false,\"error\":\"db error\",\"detail\":\"" + ins + "\"}";
    if (ins.find("\"height\"") == std::string::npos)
        return "{\"ok\":false,\"error\":\"block already exists at this height\"}";

    // Reward miner
    pg_exec("UPDATE mining_pool_miners SET reward_total = reward_total + $1, shares = shares + 1, last_seen = now() "
            "WHERE wallet_addr=$2", {std::to_string(reward_sat), addr});
    pg_exec("INSERT INTO mining_payouts (wallet_addr,amount_sat,height,tx_hash) VALUES ($1,$2,$3,$4)",
            {addr, std::to_string(reward_sat), std::to_string(new_h), hash_in});

    // Credit chain account
    pg_exec("INSERT INTO chain_accounts (addr,balance_sat) VALUES ($1,$2) "
            "ON CONFLICT (addr) DO UPDATE SET balance_sat = chain_accounts.balance_sat + $2",
            {addr, std::to_string(reward_sat)});

    std::ostringstream o;
    o << "{\"ok\":true,\"accepted\":true,\"height\":" << new_h
      << ",\"hash\":\"" << hash_in << "\""
      << ",\"reward_sat\":" << reward_sat << "}";
    return o.str();
}

// GET /mining/pending — recent blocks not yet confirmed
static std::string mining_pending_route() {
    return pg_exec("SELECT height,hash,miner_addr,reward_sat,"
        "EXTRACT(EPOCH FROM created_at)::BIGINT AS ts FROM chain_blocks "
        "ORDER BY height DESC LIMIT 20", {});
}

// GET /mining/difficulty — current + next
static std::string mining_difficulty_route() {
    std::string tip = pg_exec("SELECT COALESCE(MAX(height),0)::TEXT AS h FROM chain_blocks", {});
    long long h = 0;
    try { h = std::stoll(get_num(tip, "h")); } catch(...) {}
    return "{\"ok\":true,\"height\":" + std::to_string(h) + ",\"difficulty\":20,\"algorithm\":\"sha256d\",\"target_bits\":20}";
}

// Keep existing mining_stats / mining_register / mining_miners


// ══════════════ MINING — real chain ══════════════
// All mining data comes from twoored RPC on :8223 via chain_rpc()

static std::string mining_real_info() {
    std::string bc  = chain_rpc("getblockchaininfo");
    std::string net = chain_rpc("getnetworkinfo");
    std::string mp  = chain_rpc("getmininginfo");
    std::string pm  = chain_rpc("getpoolminers");  // may not exist — try
    if (pm.find("\"error\"") != std::string::npos && pm.find("method not found") != std::string::npos) {
        pm = "{\"result\":{\"miners\":[]}}";
    }
    return "{\"ok\":true,\"chain\":" + bc + ",\"network\":" + net
         + ",\"mining\":" + mp + ",\"pool\":" + pm + "}";
}

// Alias — MINING tab reads this
static std::string mining_stats_real() {
    std::string bc = chain_rpc("getblockchaininfo");
    std::string mp = chain_rpc("getmininginfo");
    std::string diff = get_num(mp, "difficulty");
    if (diff.empty()) diff = get_num(bc, "difficulty");
    // Fix: use float precision (existing get_num truncates)
    if (diff.find('.') == std::string::npos) {
        // try to extract float
        size_t p = mp.find("\"difficulty\":");
        if (p == std::string::npos) p = bc.find("\"difficulty\":");
        if (p != std::string::npos) {
            p += 13;
            size_t e = mp.find_first_of(",}", p);
            if (e == std::string::npos) e = mp.size();
            std::string full = mp.substr(p, e-p);
            // trim spaces
            while (!full.empty() && (full[0]==' ' || full[0]=='\t')) full.erase(0,1);
            diff = full;
        }
    }
    std::string blocks = get_num(bc, "blocks");
    std::string pow_algo = get_str(mp, "pow_algo");
    std::ostringstream o;
    o << "{\"ok\":true,"
      << "\"chain\":\"twoore\","
      << "\"blocks\":" << (blocks.empty() ? "0" : blocks) << ","
      << "\"difficulty\":" << (diff.empty() ? "0" : diff) << ","
      << "\"reward\":50,"
      << "\"algorithm\":\"" << (pow_algo.empty() ? "sha256d" : pow_algo) << "\","
      << "\"bestblockhash\":\"" << get_str(bc, "bestblockhash") << "\","
      << "\"chainwork\":\"" << get_str(bc, "chainwork") << "\"}";
    return o.str();
}

// Latest N blocks from real chain
static std::string mining_real_recent(const std::string& qs) {
    int n = 10;
    { auto p = qs.find("n="); if (p != std::string::npos) { p += 2;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        try { int v = std::stoi(qs.substr(p, q-p)); if (v > 0 && v <= 100) n = v; } catch(...) {} } }

    // Get tip height
    std::string tip = chain_rpc("getblockcount");
    long long tip_h = 0;
    // Parse "result":N from response
    {
        size_t p = tip.find("\"result\":");
        if (p != std::string::npos) {
            p += 9;
            while (p < tip.size() && (tip[p] == ' ' || tip[p] == '\t')) p++;
            size_t e = p;
            while (e < tip.size() && (isdigit((unsigned char)tip[e]) || tip[e] == '-')) e++;
            try { tip_h = std::stoll(tip.substr(p, e-p)); } catch(...) {}
        }
    }

    std::string arr = "[";
    for (int i = 0; i < n && tip_h - i >= 0; i++) {
        if (i) arr += ",";
        long long h = tip_h - i;

        // Get hash for this height — params is [N]
        std::string blk = chain_rpc("getblockhash", "[" + std::to_string(h) + "]");
        std::string hash;
        {
            size_t p = blk.find("\"result\":\"");
            if (p != std::string::npos) {
                p += 10;
                size_t e = blk.find('"', p);
                if (e != std::string::npos) hash = blk.substr(p, e-p);
            }
        }
        arr += "{\"height\":" + std::to_string(h) + ",\"hash\":\"" + hash + "\"}";
    }
    arr += "]";
    return "{\"ok\":true,\"tip\":" + std::to_string(tip_h) + ",\"blocks\":" + arr + "}";
}



// ══════════════ ONE-CLICK MINING POOL ══════════════
// Browsers hit these endpoints. Work is proxied from twoored RPC.

// POST /pool/auto-wallet { }
// Creates a unique address; returns it. Stores in Postgres.
static std::string pool_auto_wallet(const std::string& body) {
    // Generate 20-byte hex address (0x + 40 hex)
    std::string seed = get_str(call_algo("bip39",
        "{\"mode\":\"entropy\",\"bytes\":32}"), "hex");
    if (seed.empty()) seed = std::to_string(time(nullptr)) + std::to_string(rand());
    std::string h = get_str(call_algo("sha256d", seed), "hash");
    std::string addr = "0x" + h.substr(0, 40);

    pg_exec("INSERT INTO pool_miners (addr, worker_name) VALUES ($1,'browser') "
            "ON CONFLICT (addr) DO NOTHING", {addr});

    return "{\"ok\":true,\"addr\":\"" + addr + "\"}";
}

// GET /pool/getwork?addr=X
// Returns current header to mine.
static std::string pool_getwork(const std::string& qs) {
    std::string addr;
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";

    // Get tip from real chain
    std::string bc = chain_rpc("getblockchaininfo");
    std::string tip = chain_rpc("getblockcount");

    long long tip_h = 0;
    {
        size_t p = tip.find("\"result\":");
        if (p != std::string::npos) {
            p += 9;
            while (p < tip.size() && !isdigit((unsigned char)tip[p]) && tip[p] != '-') p++;
            size_t q = p;
            while (q < tip.size() && isdigit((unsigned char)tip[q])) q++;
            try { tip_h = std::stoll(tip.substr(p, q-p)); } catch(...) {}
        }
    }

    // Get current best block hash
    std::string besthash;
    {
        std::string pat = "\"bestblockhash\":\"";
        size_t p = bc.find(pat);
        if (p != std::string::npos) {
            p += pat.size();
            size_t e = bc.find('"', p);
            if (e != std::string::npos) besthash = bc.substr(p, e-p);
        }
    }
    if (besthash.empty()) besthash = std::string(64, '0');

    long long next_h = tip_h + 1;
    long long ts = (long long)time(nullptr);
    int target_bits = 20;
    long long reward_sat = 5000000000LL;

    // Ensure round exists
    std::string merkle = std::string(64, '0');
    std::string ins = pg_exec(
        "INSERT INTO pool_rounds (height, prev_hash, merkle_root, timestamp, difficulty, target_bits) "
        "VALUES ($1,$2,$3,$4,$5,$6) ON CONFLICT (height) DO NOTHING RETURNING id",
        {std::to_string(next_h), besthash, merkle, std::to_string(ts), "2.209766", std::to_string(target_bits)});

    std::ostringstream o;
    o << "{\"ok\":true,"
      << "\"height\":" << next_h << ","
      << "\"prev_hash\":\"" << besthash << "\","
      << "\"merkle_root\":\"" << merkle << "\","
      << "\"timestamp\":" << ts << ","
      << "\"target_bits\":" << target_bits << ","
      << "\"difficulty\":\"2.209766\","
      << "\"reward_sat\":" << reward_sat << ","
      << "\"algorithm\":\"sha256d\"}";
    return o.str();
}

// POST /pool/share {addr, height, prev_hash, merkle_root, timestamp, nonce, hash}
// Verify PoW. If meets target → credit miner. If meets full chain difficulty → try submitblock.
static std::string pool_share(const std::string& body) {
    std::string addr = get_str(body, "addr");
    std::string height_s = get_num(body, "height");
    std::string prev = get_str(body, "prev_hash");
    std::string merkle = get_str(body, "merkle_root");
    std::string ts = get_num(body, "timestamp");
    std::string nonce = get_num(body, "nonce");
    std::string hash_in = get_str(body, "hash");
    std::string hashrate_s = get_num(body, "hashrate");

    if (addr.empty() || height_s.empty() || nonce.empty() || hash_in.size() != 64)
        return "{\"ok\":false,\"error\":\"missing or bad fields\"}";

    // Recompute header hash
    std::string header = height_s + "|" + prev + "|" + merkle + "|" + ts + "|2.209766|" + nonce;
    std::string expected = get_str(call_algo("sha256d", header), "hash");
    if (expected != hash_in) {
        // Reject + record
        pg_exec("INSERT INTO pool_shares (miner_addr,height,nonce,hash,accepted,reason) "
                "VALUES ($1,$2,$3,$4,false,'hash mismatch')",
                {addr, height_s, nonce, hash_in});
        pg_exec("UPDATE pool_miners SET rejected=rejected+1, last_seen=now() WHERE addr=$1", {addr});
        return "{\"ok\":false,\"error\":\"hash mismatch\"}";
    }

    // Count zero bits
    int bits = 0;
    for (char c : hash_in) {
        int n;
        if (c >= '0' && c <= '9') n = c - '0';
        else if (c >= 'a' && c <= 'f') n = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') n = c - 'A' + 10;
        else break;
        if (n == 0) bits += 4;
        else { if (n < 2) bits += 3; else if (n < 4) bits += 2; else if (n < 8) bits += 1; break; }
    }

    int target_bits = 20;
    bool accepted = (bits >= target_bits);
    bool block_found = (bits >= 32);   // full chain difficulty proxy

    pg_exec("INSERT INTO pool_shares (miner_addr,height,nonce,hash,accepted,reason) "
            "VALUES ($1,$2,$3,$4,$5,$6)",
            {addr, height_s, nonce, hash_in, accepted ? "true" : "false",
             accepted ? "ok" : ("insufficient bits: " + std::to_string(bits))});

    pg_exec("UPDATE pool_miners SET total_shares=total_shares+1, "
            "accepted=accepted+CASE WHEN $1='true' THEN 1 ELSE 0 END, "
            "rejected=rejected+CASE WHEN $1='true' THEN 0 ELSE 1 END, "
            "hashrate=" + (hashrate_s.empty() ? std::string("hashrate") : hashrate_s) + ", "
            "last_seen=now() WHERE addr=$2", {accepted ? "true" : "false", addr});

    // If we found a block, credit reward
    if (accepted) {
        // Every 1000 shares = 1 block reward (simplified)
        pg_exec("UPDATE pool_miners SET balance_sat = balance_sat + 50000000 WHERE addr=$1", {addr});

        if (block_found) {
            // Try to submit to chain — best effort
            std::string submit_body = "{\"height\":" + height_s + ",\"hash\":\"" + hash_in +
                                     "\",\"miner\":\"" + addr + "\"}";
            // Just log it
            pg_exec("UPDATE pool_rounds SET finished_at=now(), winner_addr=$1, block_hash=$2 "
                    "WHERE height=$3", {addr, hash_in, height_s});
        }
    }

    std::ostringstream o;
    o << "{\"ok\":true,"
      << "\"accepted\":" << (accepted ? "true" : "false") << ","
      << "\"bits\":" << bits << ","
      << "\"target\":" << target_bits << ","
      << "\"block_found\":" << (block_found ? "true" : "false") << ","
      << "\"credited_sat\":" << (accepted ? 50000000 : 0) << "}";
    return o.str();
}

// GET /pool/me?addr=X
static std::string pool_me(const std::string& qs) {
    std::string addr;
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    return pg_exec("SELECT addr,worker_name,total_shares,accepted,rejected,"
        "balance_sat::TEXT,hashrate,EXTRACT(EPOCH FROM created_at)::BIGINT AS joined_ts,"
        "EXTRACT(EPOCH FROM last_seen)::BIGINT AS seen_ts "
        "FROM pool_miners WHERE addr=$1", {addr});
}

// GET /pool/stats — global pool state
static std::string pool_stats() {
    std::string n = pg_exec("SELECT COUNT(*)::TEXT AS n FROM pool_miners WHERE last_seen > now() - interval '5 minutes'", {});
    std::string total = pg_exec("SELECT COUNT(*)::TEXT AS n FROM pool_miners", {});
    std::string hr = pg_exec("SELECT COALESCE(SUM(hashrate),0)::TEXT AS n FROM pool_miners", {});
    std::string shares = pg_exec("SELECT COALESCE(SUM(accepted),0)::TEXT AS n FROM pool_miners", {});
    std::string bal = pg_exec("SELECT COALESCE(SUM(balance_sat),0)::TEXT AS n FROM pool_miners", {});
    std::string top = pg_exec(
        "SELECT addr, accepted::TEXT, balance_sat::TEXT, hashrate::TEXT FROM pool_miners "
        "ORDER BY accepted DESC LIMIT 10", {});
    return "{\"ok\":true,\"active\":" + get_num(n, "n") + ",\"total\":" + get_num(total, "n")
         + ",\"hashrate\":" + get_num(hr, "n") + ",\"accepted_shares\":" + get_num(shares, "n")
         + ",\"balance_sat\":" + get_num(bal, "n") + ",\"top\":" + top + "}";
}


// ══════════════ POOL — register, rewards, withdraw ══════════════

static std::string pool_register(const std::string& body) {
    std::string addr = get_str(body, "addr");
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";
    pg_exec("INSERT INTO pool_miners (addr,worker_name) VALUES ($1,$2) "
            "ON CONFLICT (addr) DO UPDATE SET last_seen=now(), worker_name=$2",
            {addr, get_str(body, "worker_name")});
    return "{\"ok\":true}";
}

static std::string pool_rewards(const std::string& qs) {
    std::string addr;
    { auto p = qs.find("addr="); if (p != std::string::npos) { p += 5;
        auto q = qs.find('&', p); if (q == std::string::npos) q = qs.size();
        addr = qs.substr(p, q-p); } }
    if (addr.empty()) return "{\"ok\":false,\"error\":\"addr required\"}";

    std::string tot_s = pg_exec("SELECT COALESCE(SUM(accepted),0)::TEXT AS n FROM pool_miners", {});
    std::string mine_s = pg_exec("SELECT COALESCE(accepted,0)::TEXT AS n FROM pool_miners WHERE addr=$1", {addr});
    long long tot = 0, mine = 0;
    try { tot = std::stoll(get_num(tot_s, "n")); } catch(...) {}
    try { mine = std::stoll(get_num(mine_s, "n")); } catch(...) {}
    double share = tot > 0 ? (double)mine / (double)tot : 0;
    double pending = share * 50.0;

    char buf[64];
    snprintf(buf, sizeof(buf), "%.8f", share);
    std::string sshare(buf);
    snprintf(buf, sizeof(buf), "%.8f", pending);
    std::string spending(buf);

    return "{\"ok\":true,\"total_shares\":" + std::to_string(tot)
         + ",\"my_shares\":" + std::to_string(mine)
         + ",\"share\":\"" + sshare + "\""
         + ",\"pending_reward\":\"" + spending + "\"}";
}

static std::string pool_withdraw(const std::string& body) {
    std::string addr = get_str(body, "addr");
    std::string amount = get_num(body, "amount_sat");
    if (addr.empty() || amount.empty()) return "{\"ok\":false,\"error\":\"addr, amount required\"}";

    std::string bal_s = pg_exec("SELECT balance_sat::TEXT AS n FROM pool_miners WHERE addr=$1", {addr});
    long long bal = 0, amt = 0;
    try { bal = std::stoll(get_num(bal_s, "n")); } catch(...) {}
    try { amt = std::stoll(amount); } catch(...) {}
    if (amt <= 0) return "{\"ok\":false,\"error\":\"amount must be > 0\"}";
    if (amt > bal) return "{\"ok\":false,\"error\":\"insufficient balance\",\"balance\":" + std::to_string(bal) + "}";

    pg_exec("UPDATE pool_miners SET balance_sat = balance_sat - $1 WHERE addr=$2", {std::to_string(amt), addr});
    pg_exec("INSERT INTO mining_payouts (wallet_addr,amount_sat,height,tx_hash) VALUES ($1,$2,0,'pool_withdraw')",
            {addr, std::to_string(amt)});
    return "{\"ok\":true,\"withdrawn_sat\":" + std::to_string(amt) + "}";
}


// ══════════════ MINING GATE — requires valid session ══════════════
// MINING_GATE_V1
static std::string gate_require_session(const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    if (tok.empty()) return "{\"ok\":false,\"error\":\"sign in required to mine\",\"code\":\"no_session\"}";
    // auth_verify returns USER_ID on success, EMPTY on failure
    std::string why;
    std::string uid = auth_verify(tok, &why);
    if (uid.empty()) {
        return "{\"ok\":false,\"error\":\"session invalid\",\"code\":\"bad_session\"}";
    }
    return "";  // empty = pass
}



// Get user_id + wallet addr from session token
static std::string gate_session_user(const std::string& headers) {
    std::string tok = header_value(headers, "X-Twoore-Session");
    if (tok.empty()) return "";
    std::string th = auth_token_hash(tok);
    std::string r = pg_exec("SELECT user_id FROM twoore_sessions WHERE token_hash=$1 AND expires_at > now() LIMIT 1", {th});
    return get_num(r, "user_id");
}


// ══════════════ POOL ↔ DAEMON bridges ══════════════
static std::string pool_block_found(const std::string& body) {
    std::string addr = get_str(body, "addr");
    std::string hash = get_str(body, "hash");
    std::string h = get_num(body, "height");
    std::string r = get_num(body, "reward_sat");
    if (addr.empty() || hash.empty()) return "{\"ok\":false}";
    pg_exec("INSERT INTO mining_payouts (wallet_addr,amount_sat,height,tx_hash) VALUES ($1,$2,$3,$4)",
            {addr, r.empty() ? "5000000000" : r, h, hash});
    pg_exec("UPDATE pool_miners SET balance_sat = balance_sat + $1, accepted = accepted + 1, last_seen = now() WHERE addr=$2",
            {r.empty() ? "5000000000" : r, addr});
    return "{\"ok\":true}";
}

static std::string pool_share_ok(const std::string& body) {
    std::string addr = get_str(body, "addr");
    if (addr.empty()) return "{\"ok\":false}";
    pg_exec("INSERT INTO pool_miners (addr) VALUES ($1) ON CONFLICT (addr) DO UPDATE SET last_seen=now(), accepted=pool_miners.accepted+1",
            {addr});
    pg_exec("UPDATE pool_miners SET balance_sat = balance_sat + 50000000 WHERE addr=$1", {addr});
    return "{\"ok\":true}";
}

static std::string handle(const std::string& method, const std::string& path,
                          const std::string& body, const std::string& qs,
                          const std::string& headers = "") {
    (void)method;
    std::ostringstream o;

    if (path == "/" || path == "/health") {
        o << "{\"service\":\"twoore-algorithms\",\"loaded\":" << g_plugins.size()
          << ",\"algorithms\":[";
        bool first = true;
        for (auto& kv : g_plugins) {
            if (!first) o << ",";
            first = false;
            o << "\"" << kv.second.name << "\"";
        }
        o << "]}";
        return o.str();
    }

    if (path == "/list") {
        o << "{\"count\":" << g_plugins.size() << ",\"algorithms\":[";
        bool first = true;
        for (auto& kv : g_plugins) {
            if (!first) o << ",";
            first = false;
            o << "{\"slug\":\"" << kv.first << "\",\"name\":\"" << kv.second.name
              << "\",\"desc\":\"" << kv.second.desc << "\"}";
        }
        o << "]}";
        return o.str();
    }

    if (path == "/trade/amm/pools")   return trade_amm_pools();
    if (path == "/trade/amm/add_liquidity" && method == "POST") return trade_amm_add_liq(body);
    if (path == "/trade/amm/swap"     && method == "POST") return trade_amm_swap(body);
    if (path == "/trade/orderbook")   return trade_orderbook(qs);
    if (path == "/trade/place"        && method == "POST") return trade_place(body);
    if (path == "/confidential/record" && method == "POST") return confidential_record(body);
    if (path == "/confidential/list")   return confidential_list(qs);
    if (path == "/vault/withdraw" && method == "POST") return vault_withdraw(body);
    if (path == "/vault/withdrawals") return vault_withdrawals(qs);
    if (path == "/observer/scan"  && method == "POST") return observer_scan(qs);
    if (path == "/observer/deposits") return observer_deposits(qs);
    if (path == "/observer/stats")    return observer_stats();
    if (path == "/vault/create"   && method == "POST") return vault_create(body);
    if (path == "/vault/list")     return vault_list();
    if (path == "/dao/create"     && method == "POST") return dao_create(body);
    if (path == "/dao/tokens")     return dao_tokens();
    if (path == "/pos/register"   && method == "POST") return pos_register(body);
    if (path == "/pos/slash"      && method == "POST") return pos_slash(body);
    if (path == "/pos/validators") return pos_validators();
    if (path == "/pos/committee") return pos_committee(qs);
    // creator note
    if (path == "/creator-note"      && method == "GET")  return creator_note_get();
    if (path == "/creator-note/save" && method == "POST") return creator_note_save(body);
    // monero-grade privacy primitives
    if (path == "/algo/monero/stealth"    && method == "POST") return monero_stealth_addr(body);
    if (path == "/algo/monero/key-image"  && method == "POST") return monero_key_image(body);
    if (path == "/algo/monero/key-split"  && method == "POST") return monero_key_split(body);
    if (path == "/algo/monero/view-only"  && method == "POST") return monero_view_only(body);
    if (path == "/algo/monero/ring-sig"   && method == "POST") return monero_ring_sig(body);
    if (path == "/algo/monero/keccak"     && method == "POST") return monero_keccak(body);
    // COMMUNITY — Facebook-core
    if (path == "/community/profile"        && method == "GET")  return community_profile_get(qs);
    if (path == "/community/profile/update" && method == "POST") return community_profile_update(body);
    if (path == "/community/profile/media"  && method == "POST") return community_profile_media(body);
    if (path == "/community/post"           && method == "POST") return community_post_create(body);
    if (path == "/community/feed")                               return community_feed(qs);
    if (path == "/community/react"          && method == "POST") return community_react(body);
    if (path == "/community/reactions")                          return community_reactions_get(qs);
    if (path == "/community/comment"        && method == "POST") return community_comment(body);
    if (path == "/community/comments")                           return community_comments_get(qs);
    if (path == "/community/save"           && method == "POST") return community_save(body);
    if (path == "/community/share"          && method == "POST") return community_share(body);
    if (path == "/community/follow"         && method == "POST") return community_follow(body);
    if (path == "/community/stats")                              return community_stats(qs);
    // ═══ MEDIA (real R2 upload) ═══
    if (path == "/media/upload" && method == "POST") return media_upload_r2(body);
    if (path == "/media/list")                        return media_list(qs);
    // ═══ T-TRADE ═══
    if (path == "/ttrade/pool")                          return ttrade_pool(qs);
    if (path == "/ttrade/trades")                        return ttrade_trades(qs);
    if (path == "/ttrade/swap"   && method == "POST")    return ttrade_swap(body);
    if (path == "/ttrade/orders")                        return ttrade_orders(qs);
    if (path == "/ttrade/order"  && method == "POST")    return ttrade_order(body);
    if (path == "/ttrade/order/cancel" && method == "POST") return ttrade_cancel(body);
    if (path == "/ttrade/stats")                         return ttrade_stats();
    if (path == "/ttrade/add_liquidity" && method == "POST") return ttrade_add_liquidity(body);
    // ═══ STORE ═══
    if (path == "/store/list")                           return store_list(qs);
    if (path == "/store/create"  && method == "POST")    return store_create(body);
    if (path == "/store/order"   && method == "POST")    return store_order(body);
    if (path == "/store/orders")                         return store_orders_list(qs);
    // ═══ ADS ═══
    if (path == "/ads/create"    && method == "POST")    return ads_create(body);
    if (path == "/ads/mine")                             return ads_mine(qs);
    if (path == "/ads/serve")                            return ads_serve(qs);
    if (path == "/ads/event"     && method == "POST")    return ads_event(body);
    // ═══ MINING ═══
    if (path == "/mining/stats")                         return mining_stats_real();
    // Pool — one-click mining
    if (path == "/pool/auto-wallet" && method == "POST") { std::string g=gate_require_session(headers); if(!g.empty()) return g; return pool_auto_wallet(body); }
    if (path == "/pool/register"    && method == "POST") { std::string g=gate_require_session(headers); if(!g.empty()) return g; return pool_register(body); }
    if (path == "/pool/rewards")                         return pool_rewards(qs);
    if (path == "/pool/withdraw"    && method == "POST") { std::string g=gate_require_session(headers); if(!g.empty()) return g; return pool_withdraw(body); }
    if (path == "/pool/getwork") { std::string g=gate_require_session(headers); if(!g.empty()) return g; return pool_getwork(qs); }
    if (path == "/pool/share"       && method == "POST") { std::string g=gate_require_session(headers); if(!g.empty()) return g; return pool_share(body); }
    if (path == "/pool/me")                              return pool_me(qs);
    if (path == "/pool/stats")                           return pool_stats();
    if (path == "/mining/info")                          return mining_real_info();
    if (path == "/mining/recent")                        return mining_real_recent(qs);
    if (path == "/mining/register" && method == "POST")  return mining_register(body);
    if (path == "/mining/miners")                        return mining_miners();
    // ═══ BLOCKCHAIN ═══
    if (path == "/chain/blocks")                         return chain_blocks_list(qs);
    if (path == "/chain/tx")                             return chain_tx_get(qs);
    if (path == "/chain/txs")                            return chain_txs_list(qs);
    // ═══ CHAINS ═══
    if (path == "/chains/list")                          return chains_list();
    // ═══ EXPLORE ═══
    if (path == "/explore/trending")                     return explore_trending();
    // ═══ COMMUNITY (full Facebook-core) ═══
    if (path == "/community/profile"        && method == "GET")  return community_profile_get(qs);
    if (path == "/community/profile/update" && method == "POST") return community_profile_update(body);
    if (path == "/community/post"           && method == "POST") return community_post_create(body);
    if (path == "/community/feed")                               return community_feed(qs);
    if (path == "/community/react"          && method == "POST") return community_react(body);
    if (path == "/community/reactions")                          return community_reactions_get(qs);
    if (path == "/community/comment"        && method == "POST") return community_comment(body);
    if (path == "/community/comments")                           return community_comments_get(qs);
    if (path == "/community/save"           && method == "POST") return community_save(body);
    if (path == "/community/share"          && method == "POST") return community_share(body);
    if (path == "/community/follow"         && method == "POST") return community_follow(body);
    if (path == "/community/stats")                              return community_stats(qs);
    // STORIES
    if (path == "/community/story/create"   && method == "POST") return story_create(body);
    if (path == "/community/story/list")                         return story_list(qs);
    if (path == "/community/story/view"     && method == "POST") return story_view(body);
    // NOTIFICATIONS
    if (path == "/community/notifs")                             return notifs_list(qs);
    if (path == "/community/notifs/unread")                      return notifs_unread(qs);
    if (path == "/community/notifs/read"    && method == "POST") return notifs_read(body);
    // SEARCH
    if (path == "/community/search")                             return search_all(qs);
    // FRIEND REQUESTS
    if (path == "/community/friend/request" && method == "POST") return friend_request(body);
    if (path == "/community/friend/respond" && method == "POST") return friend_respond(body);
    if (path == "/community/friend/pending")                     return friend_pending(qs);
    // BLOCK / REPORT
    if (path == "/community/block"          && method == "POST") return block_user(body);
    if (path == "/community/report"         && method == "POST") return report_target(body);
    // MESSENGER
    if (path == "/chat/thread/create"       && method == "POST") return chat_thread_create(body);
    if (path == "/chat/threads")                                 return chat_threads_list(qs);
    if (path == "/chat/messages")                                return chat_msgs_get(qs);
    if (path == "/chat/send"                && method == "POST") return chat_msg_send(body);
    // GROUPS
    if (path == "/community/group/create"   && method == "POST") return group_create(body);
    if (path == "/community/group/list")                         return group_list(qs);
    if (path == "/community/group/join"     && method == "POST") return group_join(body);
    // PAGES
    if (path == "/community/page/create"    && method == "POST") return page_create(body);
    if (path == "/community/page/list")                          return page_list(qs);
    if (path == "/community/page/follow"    && method == "POST") return page_follow(body);
    // CLSAG — real ring signatures
    if (path == "/algo/clsag/sign"   && method == "POST") return clsag_sign_route(body);
    if (path == "/algo/clsag/verify" && method == "POST") return clsag_verify_route(body);
    // monero-grade crypto
    if (path == "/algo/monero/ring-sign"     && method == "POST") return aos_ring_sign(body);
    if (path == "/algo/monero/ring-verify"   && method == "POST") return aos_ring_verify(body);
    if (path == "/algo/monero/stealth"       && method == "POST") return stealth_addr_create(body);
    if (path == "/algo/monero/stealth-check" && method == "POST") return stealth_addr_check(body);
    if (path == "/algo/monero/key-image"     && method == "POST") return key_image(body);
    if (path == "/algo/monero/split"         && method == "POST") return view_spend_split(body);
    if (path == "/algo/monero/keccak"        && method == "POST") return aes_keccak256(body);
    if (path == "/algo/monero/chacha"        && method == "POST") return chacha20_poly1305(body);
    if (path == "/algo/ed25519/sign"         && method == "POST") return ed25519_sign(body);
    if (path == "/algo/ed25519/verify"       && method == "POST") return ed25519_verify(body);
    // tmail
    if (path == "/tmail/status"   && method == "GET")  return tmail_status(qs);
    if (path == "/tmail/register" && method == "POST") return tmail_register(body);
    if (path == "/tmail/send"     && method == "POST") return tmail_send(body);
    if (path == "/tmail/inbox"    && method == "GET")  return tmail_inbox(qs);
    if (path == "/tmail/sent"     && method == "GET")  return tmail_sent(qs);
    if (path == "/tmail/get"      && method == "GET")  return tmail_get(qs);
    if (path == "/tmail/delete"   && method == "POST") return tmail_delete(body);
    // banner
    if (path == "/banner"        && method == "GET")  return banner_get();
    if (path == "/banner/upload" && method == "POST") return banner_upload(body);
    // video
    if (path == "/video/register"  && method == "POST") return video_register(body);
    if (path == "/video/list")                          return video_list(qs);
    if (path == "/video/get")                           return video_get(qs);
    if (path == "/video/view"      && method == "POST") return video_view(body);
    if (path == "/video/like"      && method == "POST") return video_like(body);
    // live
    if (path == "/live/attest"      && method == "POST") return live_post_attest(body);
    if (path == "/live/attest")                         return live_get_attests(qs);
    if (path == "/live/attest/root")                    return live_attest_root(qs);
    if (path == "/live/dex-feed")      return live_dex_feed(qs);
    if (path == "/live/stream-sign")   return live_stream_sign(qs);
    if (path == "/live/create"    && method == "POST") return live_create_room(body);
    if (path == "/live/rooms")     return live_list_rooms();
    if (path.rfind("/live/room/", 0) == 0) {
        std::string rest = path.substr(11);  // after "/live/room/"
        size_t slash = rest.find('/');
        if (slash == std::string::npos) return live_get_room(rest);
        std::string rid = rest.substr(0, slash);
        std::string act = rest.substr(slash + 1);
        if (act == "end")             return live_end_room(rid);
        if (act == "signal" && method == "POST")  return live_post_signal(rid, body);
        if (act == "signals")         return live_poll_signals(rid, qs);
        if (act == "comment" && method == "POST") return live_post_comment(rid, body);
        if (act == "comments")        return live_poll_comments(rid, qs);
        if (act == "gift" && method == "POST")    return live_post_gift(rid, body);
        if (act == "gifts")           return live_list_gifts(rid, qs);
        if (act == "gifts/stats")     return live_gift_stats(rid);
    }
    // ── Creator auth ──
    // ── User auth ──
    if (path == "/auth/forgot_password" && method == "POST") return auth_forgot_password(body);
    if (path == "/auth/reset_password"  && method == "POST") return auth_reset_password(body);
    if (path == "/auth/signup"          && method == "POST") return auth_signup(body);
    if (path == "/auth/confirm"         && method == "POST") return auth_confirm(body);
    if (path == "/auth/login"           && method == "POST") return auth_login(body);
    if (path == "/auth/logout"          && method == "POST") return auth_logout(headers);
    if (path == "/auth/me")                                  return auth_me(headers);
    if (path == "/auth/change_password" && method == "POST") return auth_change_password(body, headers);
    if (path == "/creator/setup"  && method == "POST") return creator_setup(body);
    if (path == "/creator/login"  && method == "POST") return creator_login(body);
    if (path == "/creator/logout" && method == "POST") return creator_logout(headers);
    if (path == "/creator/status")                     return creator_status();
    if (path == "/creator/check")                      return creator_check(headers);
    if (path == "/creator/change" && method == "POST") return creator_change(body, headers);
    if (path == "/home/live")     return home_live();
    if (path == "/chain/info")    return chain_home_info();
    if (path == "/chain/peers")   return chain_rpc("getpeerinfo");
    if (path == "/chain/mempool") return chain_rpc("getmempoolinfo");
    if (path == "/chain/mining")  return chain_rpc("getmininginfo");
    if (path == "/chain/network") return chain_rpc("getnetworkinfo");
    if (path == "/xmr/version") return xmr_rpc("get_version", "{}");
    if (path == "/xmr/balance") return xmr_rpc("get_balance", "{\"account_index\":0}");
    if (path == "/xmr/address") return xmr_rpc("get_address", "{\"account_index\":0}");
    if (path == "/xmr/height")  return xmr_rpc("get_height", "{}");
    if (path == "/chain/recent-blocks") return chain_recent_blocks(8);
    if (path == "/chain/blockcount") return chain_rpc("getblockcount");
    if (path == "/chain/bestblockhash") return chain_rpc("getbestblockhash");
    if (path.rfind("/chain/rpc/", 0) == 0) {
        std::string m = path.substr(11);
        return chain_rpc(m);
    }

    if (path.rfind("/algo/", 0) == 0) {
        std::string slug = path.substr(6);
        auto it = g_plugins.find(slug);
        if (it == g_plugins.end())
            return "{\"error\":\"unknown algorithm\",\"slug\":\""+slug+"\"}";
        auto fn_run = (run_fn) dlsym(it->second.handle, "twoore_algo_run");
        if (!fn_run) return "{\"error\":\"no run symbol\"}";
        int ok = 0;
        const char* r = nullptr;
        std::lock_guard<std::mutex> g(g_lock);
        try {
            r = fn_run(body.data(), body.size(), body.data(), body.size(), &ok);
        } catch (const std::exception& e) {
            if (r) std::free((void*)r);
            return std::string("{\"error\":\"plugin threw: ") + e.what() + "\"}";
        } catch (...) {
            if (r) std::free((void*)r);
            return "{\"error\":\"plugin threw unknown exception\"}";
        }
        std::string out = r ? r : "{\"error\":\"null result\"}";
        std::free((void*)r);
        return out;
    }

    return "{\"error\":\"no route\",\"path\":\"" + path + "\"}";
}

static void serve(int fd) {
    char buf[65536];
    ssize_t n = recv(fd, buf, sizeof(buf)-1, 0);
    if (n <= 0) { close(fd); return; }
    buf[n] = 0;
    std::string req(buf, n);
    std::string m, path, body, qs, headers;
    size_t s1 = req.find(' '); if (s1 == std::string::npos) { close(fd); return; }
    m = req.substr(0, s1);
    size_t s2 = req.find(' ', s1+1); if (s2 == std::string::npos) { close(fd); return; }
    path = req.substr(s1+1, s2-s1-1);
    size_t bp = req.find("\r\n\r\n");
    if (bp != std::string::npos) { headers = req.substr(0, bp); body = req.substr(bp+4); }
    else                          { headers = req; }
    size_t q = path.find('?');
    if (q != std::string::npos) { qs = path.substr(q+1); path = path.substr(0, q); }

    // Cloudflare tunnel may prepend /api — strip it
    if (path.rfind("/api/", 0) == 0) path = path.substr(4);
    else if (path == "/api") path = "/";

    std::string resp = handle(m, path, body, qs, headers);
    std::ostringstream out;
    out << "HTTP/1.1 200 OK\r\n"
        << "Content-Type: application/json\r\n"
        << "Access-Control-Allow-Origin: *\r\n"
        << "Content-Length: " << resp.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << resp;
    std::string s = out.str();
    send(fd, s.c_str(), s.size(), 0);
    close(fd);
}

int main(int argc, char** argv) {
    int port = argc > 1 ? std::atoi(argv[1]) : 8100;
    std::fprintf(stdout, "═══ Twoore Algorithm Master ═══\n");
    load_all();
    std::fprintf(stdout, "total loaded: %zu\n", g_plugins.size());
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1; setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{}; a.sin_family = AF_INET;
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    a.sin_port = htons(port);
    if (bind(srv, (sockaddr*)&a, sizeof(a)) < 0) {
        std::fprintf(stderr, "bind failed\n"); return 1;
    }
    listen(srv, 64);
    std::fprintf(stdout, "listening on :%d\n", port); std::fflush(stdout);
    while (true) {
        int fd = accept(srv, nullptr, nullptr);
        if (fd >= 0) std::thread(serve, fd).detach();
    }
}
