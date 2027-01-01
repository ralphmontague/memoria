
// Copyright 2017 Victor Smirnov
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


#include <memoria/reactor/linux/linux_socket_impl.hpp>
#include <memoria/reactor/socket.hpp>
#include <memoria/core/tools/bzero_struct.hpp>
#include <memoria/core/error.hpp>

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif


#include <algorithm>
#include <cerrno>
#include <cstring>

#include <netdb.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <string.h>
#include <stdint.h>


namespace memoria {
namespace reactor {

Expected<std::vector<IPAddress>> lookup_ipv4(const std::string& host)
{
    if (auto ip = parse_ipv4(U8StringView(host))) {
        return std::vector{*ip};
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;        // one of each address
    addrinfo* all = nullptr;
    if (const int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &all); rc != 0) {
        const int err = errno;
        return make_error(ErrorCode::IO, "the name \"{}\" is not known: {}", host, rc == EAI_SYSTEM ? std::strerror(err) : ::gai_strerror(rc));
    }
    std::vector<IPAddress> addresses;
    for (const addrinfo* one = all; one; one = one->ai_next) {
        const in_addr a = reinterpret_cast<const sockaddr_in*>(one->ai_addr)->sin_addr;
        if (std::ranges::none_of(addresses, [&](const IPAddress& b) { return b.to_in_addr().s_addr == a.s_addr; })) {
            addresses.push_back(IPAddress(a));
        }
    }
    ::freeaddrinfo(all);
    return addresses;
}

IPAddress::IPAddress()
{
    std::get<in_addr>(address_) = tools::make_zeroed<in_addr>();
    std::get<in_addr>(address_).s_addr = INADDR_ANY;
}
    
IPAddress::IPAddress(const char* addr, bool v4)
{
    if (v4) 
    {
        inet_pton(AF_INET, addr, &std::get<in_addr>(address_));
    }
    else {
        inet_pton(AF_INET6, addr, &address_.emplace<in6_addr>());
    }
}

IPAddress::IPAddress(uint8_t oct3, uint8_t oct2, uint8_t oct1, uint8_t oct0)
{
    auto addr = tools::make_zeroed<in_addr>();
    
    uint32_t value = ((in_addr_t)oct3) << 24 | ((in_addr_t)oct2) << 16 | ((in_addr_t)oct1) << 8 | ((in_addr_t)oct0);
    
    addr.s_addr = htonl(value);
    
    std::get<in_addr>(address_) = addr;
}

IPAddress::IPAddress(const uint8_t* octets, bool v4) 
{
    if (v4)
    {
        auto addr = tools::make_zeroed<in_addr>();
        
        for (int c = 0; c < 4; c++) {
            addr.s_addr |= ((in_addr_t)octets[c]) << (c * 8);
        }
        
        std::get<in_addr>(address_) = addr;
    }
    else {
        auto addr = tools::make_zeroed<in6_addr>();
        
        for (int c = 0; c < 16; c++) {
            addr.__in6_u.__u6_addr8[c] = octets[c];
        }
        
        address_ = addr;
    }
}    

IPAddress::IPAddress(in_addr addr): address_(addr) {}
    

std::string IPAddress::to_string() const
{
    char str[INET6_ADDRSTRLEN];
    
    if (is_v4())
    {
        if (inet_ntop(AF_INET, &std::get<in_addr>(address_), str, sizeof(str))) 
        {
            return std::string(str);
        }
        // The buffer fits any address: a failure is a programming error.
        panic("inet_ntop() of an IPv4 address failed: {}", memoria::detail::errno_text(errno));
    }
    else {
        if (inet_ntop(AF_INET6, &std::get<in6_addr>(address_), str, sizeof(str))) 
        {
            return std::string(str);
        }
        panic("inet_ntop() of an IPv6 address failed: {}", memoria::detail::errno_text(errno));
    }
}    

bool IPAddress::is_v4() const
{
    return std::holds_alternative<in_addr>(address_);
}

IPAddress::operator bool () const {
    if (is_v4()) {
        return std::get<in_addr>(address()).s_addr != 0;
    }
    else {
        return std::memcmp(&std::get<in6_addr>(address()), &in6addr_any, sizeof(in6_addr)) != 0;
    }
}

std::ostream& operator<<(std::ostream& out, const IPAddress& addr)
{
    out << addr.to_string();
    return out;
}
    
}}
