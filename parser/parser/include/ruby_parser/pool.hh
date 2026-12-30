#ifndef RUBY_PARSER_POOL_HH
#define RUBY_PARSER_POOL_HH

#include <cassert>
#include <memory>
#include <new>
#include <utility>
#include <vector>

template <typename T, std::size_t N> class pool {
public:
    pool() : _slab(new (slab)) {}

    template <typename... Args> T *alloc(Args &&...args) {
        if (_size == N) {
            push_slab();
        }
        auto *p = std::construct_at(_slab->ptr_at(_size), std::forward<Args>(args)...);
        ++_size;
        return p;
    }

    ~pool() {
        destroy_slab(_slab, _size);
        for (auto *p : _history) {
            destroy_slab(p, N);
        }
    }

protected:
    struct slab {
        alignas(T) unsigned char data[sizeof(T) * N];

        inline T *ptr_at(size_t i) {
            return reinterpret_cast<T *>(data + sizeof(T) * i);
        }
    };

    static void destroy_slab(slab *s, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            std::destroy_at(std::launder(s->ptr_at(i)));
        }
        delete s;
    }

    std::vector<slab *> _history;
    slab *_slab;
    std::size_t _size = 0; // Only the active slab can be partially full.

    void push_slab() {
        assert(_size == N);
        auto next = std::make_unique_for_overwrite<slab>();
        _history.emplace_back(_slab);
        _slab = next.release();
        _size = 0;
    }
};

#endif
