
#pragma once
#include <cstdint>
#include <optional>

namespace impl
{
template<typename T, typename K=uint64_t> class ChainingHashMap
{
using HashFunc = uint64_t(*)(K);

struct Chain
{
    Chain *next;
    K key;
    T item;
};

uint64_t buckets; // power of 2
uint64_t items;

Chain **table;

HashFunc hash_func;

static uint64_t default_hash(uint64_t key) {
    return (key ^ (key>>16)) * 11400714819323198485ULL;
}

[[nodiscard]] uint64_t hash(K key) const
{
    return hash_func(key) & (buckets-1);
}

void rehash()
{
    // inefficient, but should be fine for now
    uint64_t old_buckets = buckets;
    buckets *= 2;

    auto *old_table = table;
    table = new Chain*[buckets]();

    for (uint64_t i = 0; i < old_buckets; i++)
    {
        auto *node = old_table[i];
        while (node)
        {
            auto *next = node->next;

            Chain **chain = table + hash(node->key);
            node->next = nullptr;
            while (*chain) chain = &(*chain)->next;
            *chain = node;

            node = next;
        }
    }
    delete[] old_table;
}

public:
    uint64_t size() const { return items; }

    template<typename F> void each(F visit) const {
        for (uint64_t i = 0; i < buckets; ++i)
            for (auto *p = table[i]; p; p = p->next) visit(p->item);
    }

    explicit ChainingHashMap(uint64_t default_size, HashFunc hash_func = default_hash)
        : buckets(default_size), items(0), table(new Chain*[buckets]()), hash_func(hash_func) {}

    void remove(K key)
    {
        Chain **chain = table + hash(key);
        while (*chain)
        {
            if ((*chain)->key == key)
            {
                auto *ptr = *chain;
                *chain = (*chain)->next;
                delete ptr;

                items--;
                return;
            }
            chain = &(*chain)->next;
        }
    }

    void put(K key, T item)
    {
        Chain **chain = table + hash(key);
        while (*chain)
        {
            if ((*chain)->key == key)
            {
                (*chain)->item = item;
                return;
            }
            chain = &(*chain)->next;
        }
        *chain = new Chain{nullptr, key, item};

        items++;

        if (items > buckets*0.75f) rehash();
    }

    std::optional<T> get(K key) const
    {
        Chain *chain = table[hash(key)];
        while (chain)
        {
            if (chain->key == key) return chain->item;
            chain = chain->next;
        }
        return std::nullopt;
    }

    template <typename Visitor>
    void for_each(Visitor visit) const
    {
        for (uint64_t i = 0; i < buckets; i++) {
            for (const Chain *entry = table[i]; entry != nullptr; entry = entry->next) {
                visit(entry->key, entry->item);
            }
        }
    }
};
}
