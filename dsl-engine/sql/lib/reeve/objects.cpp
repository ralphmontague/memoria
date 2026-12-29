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

// Objects of services: how long they live (docs/reeve-services-design.md, "SV6 in detail").

#include "objects.hpp"

#include "vm_impl.hpp"

#include <format>
#include <utility>

namespace memoria::sql::reeve {

namespace {

constexpr size_t MostObjects = 10'000;

}

void ObjectO::leave()
{
    if (run) run->ended(*this);
    const Val last = std::move(stub);                    // it may hold this object: the last thing to go here
    const auto from = std::move(by);
    if (std::exchange(gone, true) || !from) return;
    from->release(id);
}

bool same_object(const ObjectO& a, const ObjectO& b) noexcept
{
    if (&a == &b) return true;
    if (!a.stub.null() || !b.stub.null()) return a.stub.is(VT::doc) && b.stub.is(VT::doc) && a.stub.obj() == b.stub.obj();
    return a.id == b.id && a.service == b.service;
}

std::string shown_object(std::string_view service, std::string_view interface)
{
    return std::format("{}.{}", service, interface.substr(interface.rfind('.') + 1));
}

Expected<Val> Run::object(const std::string& service, const std::string& interface, const ServiceObjectId& id, std::shared_ptr<ServiceHold> by, Val stub)
{
    auto* o = new ObjectO;
    Val r = Val::of(VT::object, o);                      // released with this, if it cannot be
    o->service = service;
    o->interface = interface;
    o->id = id;
    o->by = std::move(by);
    o->stub = std::move(stub);
    if (objects_.size() >= MostObjects) return fail("54000", std::format("this run has {} objects of services", MostObjects), "one that no variable has any more is given back");
    o->run = this;
    objects_.insert(o);
    return r;
}

void Run::ended(ObjectO& o) noexcept
{
    objects_.erase(&o);
    o.run = nullptr;
}

}
