
// Copyright 2014 Victor Smirnov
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



#pragma once


#include <memoria/prototypes/bt/rides/standard.hpp>
#include <memoria/containers/map/map_names.hpp>
#include <memoria/containers/map/map_tools.hpp>
#include <memoria/containers/map/map_chunk_impl.hpp>

#include <memoria/core/container/container.hpp>
#include <memoria/prototypes/bt/factory/assembly.hpp>
#include <memoria/prototypes/bt/container/bt_api.hpp>

#include <memoria/core/tools/optional.hpp>
#include <memoria/prototypes/bt/tools/bt_tools_writ_keys.hpp>

#include <vector>

namespace memoria {

namespace map {

template <typename Ctx>
struct MEMORIA_PART(bt::Access::read) CtrRApiPart {
    using MyType = bt::ReadCtr<Ctx>;


    // Types: the context Ctx

    using TreeNodePtr = typename Ctx::nodes::TreeNodePtr;
    using Position = typename Ctx::layout::Position;
    using BranchNodeEntry = typename Ctx::layout::BranchNodeEntry;
    using Profile = typename Ctx::profile;
    using ApiProfileT = ApiProfile<typename Ctx::profile>;
    using CtrSizeT = ProfileCtrSizeT<typename Ctx::profile>;
    using ShuttleTypes = bt::ShuttleTypes<Ctx>;

    using Key = bt::ctr_param<Ctx, "key">;
    using Value = bt::ctr_param<Ctx, "value">;

    using KeyView   = typename DataTypeTraits<Key>::ViewType;
    using ValueView = typename DataTypeTraits<Value>::ViewType;

    using MapChunkT = MapChunk<Key, Value, ApiProfile<Profile>>;
    using ChunkSharedPtr = IterSharedPtr<MapChunkT>;

    struct MapChunkTypes: bt::ChunkTypes<Ctx> {
      using KeyType = Key;
      using ValueType = Value;
    };

    using ChunkImplT = MapChunkImpl<MapChunkTypes>;


    template <typename LeafPath>
    using TargetType = typename Ctx::layout::template TargetType<LeafPath>;

    using KeysPath = IntList<0, 1>;
    using ValuesPath = IntList<0, 2>;


    using BranchNodeExtData = typename Ctx::nodes::BranchNodeExtData;
    using LeafNodeExtData = typename Ctx::nodes::LeafNodeExtData;
    using ContainerTypeName = typename Ctx::name;

    using WritKeys = bt::WritKeyExtData<Ctx, KeysPath>;

    // A container of Writ keys keeps its declared key type in the keys'
    // ext data (bt_tools_writ_keys.hpp).
    Expected<void> configure_types(this MyType& self, const ContainerTypeName& type_name,
        BranchNodeExtData& branch_node_ext_data,
        LeafNodeExtData& leaf_node_ext_data)
    {
        if constexpr (std::is_same_v<Key, WritKey>) {
            return WritKeys::configure(type_name.key(), branch_node_ext_data, leaf_node_ext_data);
        }
        return {};
    }

    // The declared key type of a container of Writ keys.
    Expected<const DatatypeDescr*> ctr_writ_key_type(this const MyType& self) requires std::is_same_v<Key, WritKey> {
        return WritKeys::key_type(self.leaf_node_ext_data());
    }

    // A key given to the container: for Writ keys, a key image of the
    // declared type (INVALID_ARGUMENT otherwise).
    Expected<void> ctr_check_key(this const MyType& self, const KeyView& key)
    {
        if constexpr (std::is_same_v<Key, WritKey>) {
            return WritKeys::check(self.leaf_node_ext_data(), key);
        }
        else {
            return {};
        }
    }

    ChunkSharedPtr seek_entry(this const MyType& self, CtrSizeT num)
    {
        return value_or_throw(self.ctr_seek_entry(num));
    }

    Expected<IterSharedPtr<ChunkImplT>> ctr_seek_entry(this const MyType& self, CtrSizeT num)
    {
        return self.template ctr_ride_root<bt::rides::standard::seek>(std::type_identity<ChunkImplT>{}, static_cast<uint64_t>(num));
    }

    Expected<IterSharedPtr<ChunkImplT>> ctr_map_find(this const MyType& self, const KeyView& k)
    {
        LOGOS_TRY_VOID(self.ctr_check_key(k));
        if constexpr (InPlace)
        {
            InPlaceSpot spot [[indeterminate]];
            spot.leaf = nullptr;
            self.ctr_find_in_place(k, spot);
            if (spot.leaf) [[likely]] {
                return self.ctr_iterator_at(spot);
            }
        }
        return self.template ctr_ride_root<bt::rides::standard::find_key>(std::type_identity<ChunkImplT>{}, k);
    }


    // Point operations without an iterator. Numbers in a store of resident
    // blocks (IStoreBase::resident_block()): the descent reads the nodes by
    // their addresses, no path of handles, no counts written into the blocks
    // it reads. What it finds is good until the container changes.
    // Copy-on-write profiles only: a store of the other one (LMDB) has no
    // resident blocks.
    static constexpr bool InPlace = ProfileIsCoW<Profile> &&
        std::is_integral_v<KeyView> && std::is_arithmetic_v<ValueView> &&
        sizeof(KeyView) % PackedAllocationAlignment == 0 && sizeof(ValueView) % PackedAllocationAlignment == 0 &&
        requires (typename Ctx::nodes::BranchNodeSO node, const typename Ctx::nodes::TreeNodeConstPtr& ptr) {
            node.node()->values()[0].id();
            ptr->header().snapshot_id();
        };

    struct InPlaceSpot {
        static constexpr size_t MaxLevels = 16;

        typename Ctx::nodes::LeafNode* leaf{};      // null: not in place
        size_t pos{};                               // the first key not less, or the leaf's size
        size_t size{};
        const KeyView* keys{};                      // the leaf's, `size` of them
        size_t levels{};                            // the branches', nodes[1..levels]
        typename Ctx::nodes::BranchNode* nodes[MaxLevels];
        size_t idx[MaxLevels];
    };

    // Where `key` is or goes.
    void ctr_find_in_place(this const MyType& self, const KeyView& key, InPlaceSpot& spot)
    {
        using LeafNode      = typename Ctx::nodes::LeafNode;
        using LeafNodeSO    = typename Ctx::nodes::LeafNodeSO;
        using BranchNode    = typename Ctx::nodes::BranchNode;
        using BranchNodeSO  = typename Ctx::nodes::BranchNodeSO;
        using BranchKeysPath = typename Ctx::layout::Paths::template BranchPathOfLeaf<KeysPath>;

        using NodeBase = std::remove_const_t<typename TreeNodePtr::BlockType>;
        MyType* ctr = const_cast<MyType*>(&self);     // as the dispatchers: a node's adaptor reads it

        auto resident = [&](const auto& id) {
            return ptr_cast<NodeBase>(self.store().resident_block(id));
        };
        NodeBase* block = resident(self.root());
        if (!block || !block->is_root() || block->header().ctr_type_hash() != self.hash()) {
            return;
        }

        size_t level = static_cast<size_t>(block->level());
        if (level >= InPlaceSpot::MaxLevels) {
            return;
        }
        spot.levels = level;

        while (level > 0)
        {
            if (block->block_type_hash() != BranchNode::BLOCK_HASH) [[unlikely]] {
                return;
            }
            BranchNode* branch = static_cast<BranchNode*>(block);
            const BranchNodeSO node(ctr, branch);
            const auto keys_buffer = node.template substream<BranchKeysPath>();
            using KeysBuffer = std::remove_cvref_t<decltype(keys_buffer)>;
            const auto keys = keys_buffer.span(0);
            size_t idx = KeysBuffer::template bound_in<false>(keys, key);
            if (idx == keys.size()) {
                if (keys.empty()) [[unlikely]] return;
                idx--;      // past the last key: the last child's end
            }
            spot.nodes[level] = branch;
            spot.idx[level] = idx;
            block = resident(branch->values()[idx].id());
            level--;
            self.ctr_prefetch_node(block, level);
            if (!block || static_cast<size_t>(block->level()) != level || block->is_root() ||
                    block->header().ctr_type_hash() != self.hash()) [[unlikely]] {
                return;     // damaged: the general way reports it
            }
        }

        if (block->block_type_hash() != LeafNode::BLOCK_HASH) [[unlikely]] {
            return;
        }
        LeafNode* leaf = static_cast<LeafNode*>(block);
        const LeafNodeSO node(ctr, leaf);
        const auto keys_buffer = node.template substream<KeysPath>();
        using KeysBuffer = std::remove_cvref_t<decltype(keys_buffer)>;
        if (!keys_buffer || !node.template substream<ValuesPath>()) [[unlikely]] {
            return;
        }
        const auto keys = keys_buffer.span(0);
        spot.pos = KeysBuffer::template bound_in<false>(keys, key);
        spot.size = keys.size();
        spot.keys = keys.data();
        spot.leaf = leaf;
    }

    // The iterator at a found place, as a ride from the root leaves it
    // (ctr_ride_root()): the path's handles are taken by the children the
    // descent chose, the prefixes stay pending.
    Expected<IterSharedPtr<ChunkImplT>> ctr_iterator_at(this const MyType& self, const InPlaceSpot& spot)
    {
        IterSharedPtr<ChunkImplT> state = self.make_block_iterator_state(std::type_identity<ChunkImplT>{});
        auto& path = state->path();
        path.resize(spot.levels + 1);
        LOGOS_TRY(path[spot.levels], self.ctr_get_root_node());
        for (size_t level = spot.levels; level > 0; level--) {
            LOGOS_TRY(path[level - 1], self.ctr_get_block(spot.nodes[level]->values()[spot.idx[level]].id()));
        }
        state->iter_set_prefix_pending(spot.idx);
        if (spot.pos < spot.size) [[likely]] {
            state->finish_ride_at(spot.pos, spot.size, spot.keys[spot.pos], self.ctr_value_at(spot));
        }
        else {
            state->finish_ride(spot.pos, spot.size);
        }
        state->iter_prefix_source("ctr_iterator_at");
        return state;
    }

    // The value of a found entry (spot.pos < spot.size).
    ValueView ctr_value_at(this const MyType& self, const InPlaceSpot& spot)
        requires InPlace
    {
        const typename Ctx::nodes::LeafNodeSO node(const_cast<MyType*>(&self), spot.leaf);
        return node.template substream<ValuesPath>().span(0)[spot.pos];
    }

    // Whether the key is there, its value in `value` if so; nothing when not
    // read so (a store whose blocks are not resident, a damaged node).
    Optional<bool> ctr_read_value(this const MyType& self, const KeyView& key, ValueView& value)
        requires InPlace
    {
        InPlaceSpot spot [[indeterminate]];
        spot.leaf = nullptr;
        self.ctr_find_in_place(key, spot);
        if (!spot.leaf) {
            return {};
        }
        if (spot.pos == spot.size || spot.keys[spot.pos] != key) {
            return false;
        }
        value = self.ctr_value_at(spot);
        return true;
    }

    IterSharedPtr<MapChunk<Key, Value, ApiProfileT>> find(this const MyType& self, const KeyView& key)
    {
        return value_or_throw(self.ctr_map_find(key));
    }
};

} // namespace map


}

namespace memoria::map {

// The read functions of ICtrApi<Map<K, V>>.
template <typename Ctx, typename Base>
struct ReadApi: Base {
    using Part      = CtrRApiPart<Ctx>;
    using KeyView   = typename Part::KeyView;
    using CtrSizeT  = ApiProfileCtrSizeT<ApiProfile<typename Ctx::profile>>;
    using ChunkPtr  = IterSharedPtr<MapChunk<typename Part::Key, typename Part::Value, ApiProfile<typename Ctx::profile>>>;

    CtrSizeT size() const override {
        return this->adapted().bt::FindPart<Ctx>::size();
    }

    ChunkPtr find(const KeyView& key) const override {
        return this->adapted().Part::find(key);
    }

    Optional<bool> read_value(const KeyView& key, DTTViewType<typename Part::Value>& value) const override {
        if constexpr (Part::InPlace) {
            return this->adapted().Part::ctr_read_value(key, value);
        }
        else {
            return {};
        }
    }

    ChunkPtr seek_entry(CtrSizeT num) const override {
        return this->adapted().Part::seek_entry(num);
    }
};

}
