// Copyright 2026 Ralph Montague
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

// For LD_PRELOAD (copies_test.py, "named"): getaddrinfo() by the file HOSTS_FILE, which is read at each call. A line is a name and its addresses; none: the name
// is not known; "silent": there is no answer till the file says something else. Names that are not in the file are the system's.

#include <dlfcn.h>
#include <netdb.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

extern "C" int getaddrinfo(const char* host, const char* service, const addrinfo* hints, addrinfo** all)
{
    using Fn = int (*)(const char*, const char*, const addrinfo*, addrinfo**);
    static const Fn system = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "getaddrinfo"));
    const char* const file = std::getenv("HOSTS_FILE");
    while (host && file) {
        std::ifstream in(file);
        std::string line;
        bool found = false, silent = false;
        addrinfo* first = nullptr;
        addrinfo** last = &first;
        while (!found && std::getline(in, line)) {
            std::istringstream words(line);
            std::string word;
            if (!(words >> word) || word != host) continue;
            found = true;
            while (words >> word) {
                if (word == "silent") silent = true;
                else if (const int rc = system(word.c_str(), service, hints, last); rc != 0) return rc;
                else while (*last) last = &(*last)->ai_next;
            }
        }
        if (!found) break;
        if (!silent) {
            *all = first;
            return first ? 0 : EAI_NONAME;
        }
        ::usleep(20'000);
    }
    return system(host, service, hints, all);
}
