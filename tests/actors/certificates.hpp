// Copyright 2027 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Certificates for the tests of a group's links (docs/group-links-design.md): an authority, and whatever it or another one signs, as files.

#pragma once

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

namespace memoria::tests {

// What goes wrong here is a fault of the test.
inline void have(bool what, const char* name)
{
    if (!what) {
        std::fprintf(stderr, "certificates.hpp: %s\n", name);
        std::abort();
    }
}

struct Certificate {
    std::string chain, key;             // files
};

class Authority {
    using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
    std::filesystem::path dir_;
    std::string name_;
    Key key_{nullptr, EVP_PKEY_free};
    Cert cert_{nullptr, X509_free};
    std::atomic<long> serial_{1};

    static void extend(X509* cert, X509* issuer, int nid, const char* value)
    {
        X509V3_CTX ctx;
        X509V3_set_ctx_nodb(&ctx);
        X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
        X509_EXTENSION* const ext = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
        have(ext, value);
        X509_add_ext(cert, ext, -1);
        X509_EXTENSION_free(ext);
    }
    Cert make(const std::string& cn, EVP_PKEY* key, long from, long till, const char* names, const char* uses)
    {
        Cert cert(X509_new(), X509_free);
        X509* const x = cert.get();
        X509_set_version(x, X509_VERSION_3);
        ASN1_INTEGER_set(X509_get_serialNumber(x), serial_++);
        X509_gmtime_adj(X509_getm_notBefore(x), from);
        X509_gmtime_adj(X509_getm_notAfter(x), till);
        X509_set_pubkey(x, key);
        X509_NAME_add_entry_by_txt(X509_get_subject_name(x), "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char*>(cn.data()), int(cn.size()), -1, 0);
        X509* const issuer = cert_ ? cert_.get() : x;
        X509_set_issuer_name(x, X509_get_subject_name(issuer));
        extend(x, issuer, NID_basic_constraints, cert_ ? "critical,CA:FALSE" : "critical,CA:TRUE");
        if (names) extend(x, issuer, NID_subject_alt_name, names);
        if (uses) extend(x, issuer, NID_ext_key_usage, uses);
        have(X509_sign(x, key_.get(), EVP_sha256()) != 0, "sign");
        return cert;
    }
    static void write(const std::string& path, auto&& how)
    {
        // Under another name first: who reads it now has the old one or the new one.
        const std::string aside = path + ".new";
        FILE* const f = std::fopen(aside.c_str(), "w");
        have(f, path.c_str());
        have(how(f) == 1, "write");
        std::fclose(f);
        std::filesystem::permissions(aside, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
        std::filesystem::rename(aside, path);
    }

public:
    // `dir` is there. Two authorities of one directory have different names.
    Authority(std::filesystem::path dir, std::string name): dir_(std::move(dir)), name_(std::move(name))
    {
        key_.reset(EVP_EC_gen("P-256"));
        have(bool(key_), "a key");
        cert_ = make(name_, key_.get(), -3600, 24 * 3600, nullptr, nullptr);
        write(file(), [&](FILE* f) { return PEM_write_X509(f, cert_.get()); });
    }

    std::string file() const { return (dir_ / (name_ + ".crt")).string(); }

    struct What {
        std::string names;                                  // "DNS:node-1,IP:127.0.0.1"; empty: none
        std::string uses{"serverAuth,clientAuth"};          // empty: it does not say
        long from{-3600}, till{24 * 3600};                  // seconds from now
        std::string cn{};                                   // empty: the file's name
    };
    // `file`: of the two files, without the end. One that is there is written anew.
    Certificate sign(const std::string& file, const What& what)
    {
        Key key(EVP_EC_gen("P-256"), EVP_PKEY_free);
        have(bool(key), "a key");
        const auto cert = make(what.cn.empty() ? file : what.cn, key.get(), what.from, what.till, what.names.empty() ? nullptr : what.names.c_str(),
                               what.uses.empty() ? nullptr : what.uses.c_str());
        Certificate c{(dir_ / (file + ".crt")).string(), (dir_ / (file + ".key")).string()};
        write(c.key, [&](FILE* f) { return PEM_write_PrivateKey(f, key.get(), nullptr, nullptr, 0, nullptr, nullptr); });
        write(c.chain, [&](FILE* f) { return PEM_write_X509(f, cert.get()); });
        return c;
    }
};

}
