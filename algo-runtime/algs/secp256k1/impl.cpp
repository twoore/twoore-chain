// secp256k1 — ECDSA + Schnorr signatures over the Bitcoin curve
// Links against real libsecp256k1 (the same one Bitcoin Core uses)
#include "../../include/algo_api.h"
#include <secp256k1.h>
#include <cstdio>
#include <secp256k1_recovery.h>
#include <secp256k1_schnorrsig.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_ecdh.h>
#include <cstring>
#include <cstdlib>
#include <string>
#include <sstream>
#include <iomanip>
#include <stdexcept>

namespace {

secp256k1_context* ctx() {
    static secp256k1_context* c = []{
        auto* p = secp256k1_context_create(SECP256K1_CONTEXT_SIGN | SECP256K1_CONTEXT_VERIFY);
        unsigned char seed[32];
        FILE* f = std::fopen("/dev/urandom", "rb");
        bool got = false;
        if (f) {
            got = (std::fread(seed, 1, 32, f) == 32);
            std::fclose(f);
        }
        if (!got) {
            // fallback: deterministic but unique per process
            for (int i = 0; i < 32; i++) seed[i] = (unsigned char)(i * 7 + 13);
        }
        int rc = secp256k1_context_randomize(p, seed);
        if (!rc) {
            // Randomize failed — context is still valid for sign/verify, just
            // not hardened against side-channel attacks. Log once to stderr.
            std::fprintf(stderr, "[secp256k1] WARN: context_randomize failed\n");
        }
        return p;
    }();
    return c;
}

bool from_hex(const std::string& h, std::string& out, std::string& err){
    if (h.size() % 2 != 0) { err = "hex has odd length (" + std::to_string(h.size()) + ")"; return false; }
    auto nyb = [](char c)->int{
        if(c>='0'&&c<='9') return c-'0';
        if(c>='a'&&c<='f') return c-'a'+10;
        if(c>='A'&&c<='F') return c-'A'+10;
        return -1;
    };
    out.clear(); out.reserve(h.size()/2);
    for (size_t i = 0; i < h.size(); i += 2) {
        int a = nyb(h[i]), b = nyb(h[i+1]);
        if (a < 0 || b < 0) { err = "non-hex char at " + std::to_string(i); return false; }
        out.push_back((char)((a << 4) | b));
    }
    return true;
}

std::string to_hex(const unsigned char* d, size_t n){
    std::ostringstream o; o << std::hex << std::setfill('0');
    for (size_t i = 0; i < n; i++) o << std::setw(2) << (int)d[i];
    return o.str();
}

std::string jstr(const std::string& j, const std::string& k){
    std::string pat = "\"" + k + "\"";
    size_t p = j.find(pat); if (p == std::string::npos) return "";
    p = j.find(':', p); if (p == std::string::npos) return "";
    p = j.find('"', p); if (p == std::string::npos) return "";
    size_t q = p + 1;
    while (q < j.size() && j[q] != '"') { if (j[q] == '\\') q++; q++; }
    return j.substr(p+1, q-p-1);
}

char* dup_str(const std::string& s){
    char* p = (char*)std::malloc(s.size() + 1);
    if (p) std::memcpy(p, s.data(), s.size() + 1);
    return p;
}

} // anon

extern "C" const char* twoore_algo_name(void)    { return "secp256k1 ECDSA"; }
extern "C" const char* twoore_algo_version(void) { return "1.0"; }
extern "C" const char* twoore_algo_desc(void)    {
    return "ECDSA + Schnorr + ECDH over secp256k1 (Bitcoin curve), via libsecp256k1";
}

extern "C" const char* twoore_algo_run(const char* raw, size_t raw_len,
                                       const char* json, size_t json_len,
                                       int* ok){
    *ok = 0;
    try {
        std::string j = (json && json_len) ? std::string(json, json_len) : std::string();
        if (j.empty() && raw && raw_len) j.assign(raw, raw_len);

        std::string mode = jstr(j, "mode");
        if (mode.empty()) mode = "pubkey";

        std::string err;
        auto C = ctx();

        // ─────────── pubkey from private key ───────────
        if (mode == "pubkey") {
            std::string sk_hex = jstr(j, "privkey");
            std::string sk_raw;
            if (!from_hex(sk_hex, sk_raw, err) || sk_raw.size() != 32)
                return dup_str("{\"error\":\"privkey: need 32-byte hex\"}");

            secp256k1_pubkey pk;
            if (!secp256k1_ec_pubkey_create(C, &pk, (const unsigned char*)sk_raw.data()))
                return dup_str("{\"error\":\"invalid private key (out of range or zero)\"}");

            unsigned char comp[33], uncomp[65];
            size_t clen = 33, ulen = 65;
            secp256k1_ec_pubkey_serialize(C, comp,   &clen, &pk, SECP256K1_EC_COMPRESSED);
            secp256k1_ec_pubkey_serialize(C, uncomp, &ulen, &pk, SECP256K1_EC_UNCOMPRESSED);

            std::ostringstream o;
            o << "{\"algorithm\":\"secp256k1\",\"mode\":\"pubkey\","
              << "\"privkey\":\"" << sk_hex << "\","
              << "\"pubkey_compressed\":\"" << to_hex(comp, 33) << "\","
              << "\"pubkey_uncompressed\":\"" << to_hex(uncomp, 65) << "\"}";
            *ok = 1;
            return dup_str(o.str());
        }

        // ─────────── ECDSA sign ───────────
        if (mode == "sign") {
            std::string sk_hex = jstr(j, "privkey");
            std::string mh_hex = jstr(j, "msghash");
            std::string sk_raw, mh_raw;
            if (!from_hex(sk_hex, sk_raw, err) || sk_raw.size() != 32)
                return dup_str("{\"error\":\"privkey: need 32-byte hex\"}");
            if (!from_hex(mh_hex, mh_raw, err) || mh_raw.size() != 32)
                return dup_str("{\"error\":\"msghash: need 32-byte hex\"}");

            secp256k1_ecdsa_signature sig;
            if (!secp256k1_ecdsa_sign(C, &sig, (const unsigned char*)mh_raw.data(),
                                      (const unsigned char*)sk_raw.data(), nullptr, nullptr))
                return dup_str("{\"error\":\"sign failed (invalid key?)\"}");

            unsigned char compact[64];
            secp256k1_ecdsa_signature_serialize_compact(C, compact, &sig);

            std::ostringstream o;
            o << "{\"algorithm\":\"secp256k1\",\"mode\":\"sign\","
              << "\"signature\":\"" << to_hex(compact, 64) << "\","
              << "\"msghash\":\"" << mh_hex << "\"}";
            *ok = 1;
            return dup_str(o.str());
        }

        // ─────────── ECDSA verify ───────────
        if (mode == "verify") {
            std::string pk_hex = jstr(j, "pubkey");
            std::string mh_hex = jstr(j, "msghash");
            std::string sg_hex = jstr(j, "signature");
            std::string pk_raw, mh_raw, sg_raw;
            if (!from_hex(pk_hex, pk_raw, err) || (pk_raw.size() != 33 && pk_raw.size() != 65))
                return dup_str("{\"error\":\"pubkey: need 33 or 65-byte hex\"}");
            if (!from_hex(mh_hex, mh_raw, err) || mh_raw.size() != 32)
                return dup_str("{\"error\":\"msghash: need 32-byte hex\"}");
            if (!from_hex(sg_hex, sg_raw, err) || sg_raw.size() != 64)
                return dup_str("{\"error\":\"signature: need 64-byte hex\"}");

            secp256k1_pubkey pk;
            if (!secp256k1_ec_pubkey_parse(C, &pk, (const unsigned char*)pk_raw.data(), pk_raw.size()))
                return dup_str("{\"error\":\"invalid pubkey encoding\"}");

            secp256k1_ecdsa_signature sig;
            if (!secp256k1_ecdsa_signature_parse_compact(C, &sig, (const unsigned char*)sg_raw.data()))
                return dup_str("{\"error\":\"invalid signature encoding\"}");

            int valid = secp256k1_ecdsa_verify(C, &sig, (const unsigned char*)mh_raw.data(), &pk);

            std::ostringstream o;
            o << "{\"algorithm\":\"secp256k1\",\"mode\":\"verify\","
              << "\"valid\":" << (valid ? "true" : "false") << "}";
            *ok = 1;
            return dup_str(o.str());
        }

        // ─────────── Schnorr (BIP340) sign ───────────
        if (mode == "schnorr_sign") {
            std::string sk_hex = jstr(j, "privkey");
            std::string mh_hex = jstr(j, "msghash");
            std::string sk_raw, mh_raw;
            if (!from_hex(sk_hex, sk_raw, err) || sk_raw.size() != 32)
                return dup_str("{\"error\":\"privkey: need 32-byte hex\"}");
            if (!from_hex(mh_hex, mh_raw, err) || mh_raw.size() != 32)
                return dup_str("{\"error\":\"msghash: need 32-byte hex\"}");

            secp256k1_keypair kp;
            if (!secp256k1_keypair_create(C, &kp, (const unsigned char*)sk_raw.data()))
                return dup_str("{\"error\":\"invalid private key\"}");

            unsigned char sig64[64];
            if (!secp256k1_schnorrsig_sign32(C, sig64, (const unsigned char*)mh_raw.data(),
                                             &kp, nullptr))
                return dup_str("{\"error\":\"schnorr sign failed\"}");

            secp256k1_xonly_pubkey xpk;
            secp256k1_keypair_xonly_pub(C, &xpk, nullptr, &kp);
            unsigned char xpk_ser[32];
            secp256k1_xonly_pubkey_serialize(C, xpk_ser, &xpk);

            std::ostringstream o;
            o << "{\"algorithm\":\"secp256k1\",\"mode\":\"schnorr_sign\","
              << "\"signature\":\"" << to_hex(sig64, 64) << "\","
              << "\"xonly_pubkey\":\"" << to_hex(xpk_ser, 32) << "\"}";
            *ok = 1;
            return dup_str(o.str());
        }

        // ─────────── Schnorr verify ───────────
        if (mode == "schnorr_verify") {
            std::string xpk_hex = jstr(j, "xonly_pubkey");
            std::string mh_hex  = jstr(j, "msghash");
            std::string sg_hex  = jstr(j, "signature");
            std::string xpk_raw, mh_raw, sg_raw;
            if (!from_hex(xpk_hex, xpk_raw, err) || xpk_raw.size() != 32)
                return dup_str("{\"error\":\"xonly_pubkey: need 32-byte hex\"}");
            if (!from_hex(mh_hex, mh_raw, err) || mh_raw.size() != 32)
                return dup_str("{\"error\":\"msghash: need 32-byte hex\"}");
            if (!from_hex(sg_hex, sg_raw, err) || sg_raw.size() != 64)
                return dup_str("{\"error\":\"signature: need 64-byte hex\"}");

            secp256k1_xonly_pubkey xpk;
            if (!secp256k1_xonly_pubkey_parse(C, &xpk, (const unsigned char*)xpk_raw.data()))
                return dup_str("{\"error\":\"invalid xonly pubkey\"}");

            int valid = secp256k1_schnorrsig_verify(C, (const unsigned char*)sg_raw.data(),
                                                    (const unsigned char*)mh_raw.data(),
                                                    32, &xpk);
            std::ostringstream o;
            o << "{\"algorithm\":\"secp256k1\",\"mode\":\"schnorr_verify\","
              << "\"valid\":" << (valid ? "true" : "false") << "}";
            *ok = 1;
            return dup_str(o.str());
        }

        // ─────────── ECDH (shared secret) ───────────
        if (mode == "ecdh") {
            std::string sk_hex = jstr(j, "privkey");
            std::string pk_hex = jstr(j, "pubkey");
            std::string sk_raw, pk_raw;
            if (!from_hex(sk_hex, sk_raw, err) || sk_raw.size() != 32)
                return dup_str("{\"error\":\"privkey: need 32-byte hex\"}");
            if (!from_hex(pk_hex, pk_raw, err) || (pk_raw.size() != 33 && pk_raw.size() != 65))
                return dup_str("{\"error\":\"pubkey: need 33 or 65-byte hex\"}");

            secp256k1_pubkey pk;
            if (!secp256k1_ec_pubkey_parse(C, &pk, (const unsigned char*)pk_raw.data(), pk_raw.size()))
                return dup_str("{\"error\":\"invalid pubkey\"}");

            unsigned char secret[32];
            if (!secp256k1_ecdh(C, secret, &pk, (const unsigned char*)sk_raw.data(),
                                nullptr, nullptr))
                return dup_str("{\"error\":\"ecdh failed\"}");

            std::ostringstream o;
            o << "{\"algorithm\":\"secp256k1\",\"mode\":\"ecdh\","
              << "\"shared_secret\":\"" << to_hex(secret, 32) << "\"}";
            *ok = 1;
            return dup_str(o.str());
        }

        
    // ─── multiply: r*V (ECDH shared point), returned as "hash" ───
    if (mode == "multiply") {
        std::string sk_hex = jstr(j, "privkey");
        std::string pk_hex = jstr(j, "pubkey");
        std::string sk_raw, pk_raw, err;
        if (!from_hex(sk_hex, sk_raw, err) || sk_raw.size() != 32)
            return dup_str("{\"error\":\"multiply: privkey must be 32 bytes\"}");
        if (!from_hex(pk_hex, pk_raw, err) || (pk_raw.size() != 33 && pk_raw.size() != 65))
            return dup_str("{\"error\":\"multiply: invalid pubkey\"}");
        secp256k1_pubkey pk;
        if (!secp256k1_ec_pubkey_parse(C, &pk, (const unsigned char*)pk_raw.data(), pk_raw.size()))
            return dup_str("{\"error\":\"multiply: parse failed\"}");
        if (!secp256k1_ec_pubkey_tweak_mul(C, &pk, (const unsigned char*)sk_raw.data()))
            return dup_str("{\"error\":\"multiply: tweak failed\"}");
        unsigned char comp[33]; size_t clen = 33;
        secp256k1_ec_pubkey_serialize(C, comp, &clen, &pk, SECP256K1_EC_COMPRESSED);
        std::ostringstream o;
        o << "{\"algorithm\":\"secp256k1\",\"mode\":\"multiply\",\"hash\":\"" << to_hex(comp, 33) << "\"}";
        return dup_str(o.str());
    }

    // ─── scalar_to_pubkey: scalar*G, returned as "pubkey" ───
    if (mode == "scalar_to_pubkey") {
        std::string s_hex = jstr(j, "scalar");
        std::string sk_raw, err;
        if (!from_hex(s_hex, sk_raw, err) || sk_raw.size() != 32)
            return dup_str("{\"error\":\"scalar_to_pubkey: scalar must be 32 bytes\"}");
        secp256k1_pubkey pk;
        if (!secp256k1_ec_pubkey_create(C, &pk, (const unsigned char*)sk_raw.data()))
            return dup_str("{\"error\":\"scalar_to_pubkey: create failed\"}");
        unsigned char comp[33]; size_t clen = 33;
        secp256k1_ec_pubkey_serialize(C, comp, &clen, &pk, SECP256K1_EC_COMPRESSED);
        std::ostringstream o;
        o << "{\"algorithm\":\"secp256k1\",\"mode\":\"scalar_to_pubkey\",\"pubkey\":\"" << to_hex(comp, 33) << "\"}";
        return dup_str(o.str());
    }

    // ─── pubkey_add: A + B, returned as "pubkey" ───
    if (mode == "pubkey_add") {
        std::string a_hex = jstr(j, "a");
        std::string b_hex = jstr(j, "b");
        std::string a_raw, b_raw, err;
        if (!from_hex(a_hex, a_raw, err) || (a_raw.size() != 33 && a_raw.size() != 65))
            return dup_str("{\"error\":\"pubkey_add: invalid a\"}");
        if (!from_hex(b_hex, b_raw, err) || (b_raw.size() != 33 && b_raw.size() != 65))
            return dup_str("{\"error\":\"pubkey_add: invalid b\"}");
        secp256k1_pubkey pa, pb;
        if (!secp256k1_ec_pubkey_parse(C, &pa, (const unsigned char*)a_raw.data(), a_raw.size()))
            return dup_str("{\"error\":\"pubkey_add: parse a failed\"}");
        if (!secp256k1_ec_pubkey_parse(C, &pb, (const unsigned char*)b_raw.data(), b_raw.size()))
            return dup_str("{\"error\":\"pubkey_add: parse b failed\"}");
        const secp256k1_pubkey* arr[] = {&pa, &pb};
        secp256k1_pubkey out;
        if (!secp256k1_ec_pubkey_combine(C, &out, arr, 2))
            return dup_str("{\"error\":\"pubkey_add: combine failed\"}");
        unsigned char comp[33]; size_t clen = 33;
        secp256k1_ec_pubkey_serialize(C, comp, &clen, &out, SECP256K1_EC_COMPRESSED);
        std::ostringstream o;
        o << "{\"algorithm\":\"secp256k1\",\"mode\":\"pubkey_add\",\"pubkey\":\"" << to_hex(comp, 33) << "\"}";
        return dup_str(o.str());
    }

    // ─── privkey_to_pubkey: privkey*G, returned as "pubkey" ───
    if (mode == "privkey_to_pubkey") {
        std::string sk_hex = jstr(j, "privkey");
        std::string sk_raw, err;
        if (!from_hex(sk_hex, sk_raw, err) || sk_raw.size() != 32)
            return dup_str("{\"error\":\"privkey_to_pubkey: privkey must be 32 bytes\"}");
        secp256k1_pubkey pk;
        if (!secp256k1_ec_pubkey_create(C, &pk, (const unsigned char*)sk_raw.data()))
            return dup_str("{\"error\":\"privkey_to_pubkey: create failed\"}");
        unsigned char comp[33]; size_t clen = 33;
        secp256k1_ec_pubkey_serialize(C, comp, &clen, &pk, SECP256K1_EC_COMPRESSED);
        std::ostringstream o;
        o << "{\"algorithm\":\"secp256k1\",\"mode\":\"privkey_to_pubkey\",\"pubkey\":\"" << to_hex(comp, 33) << "\"}";
        return dup_str(o.str());
    }

    return dup_str("{\"error\":\"mode must be pubkey|sign|verify|schnorr_sign|schnorr_verify|ecdh\"}");
    } catch (const std::exception& e) {
        return dup_str(std::string("{\"error\":\"") + e.what() + "\"}");
    }
}
