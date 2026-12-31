#pragma once

#include <memory>
#include <new>
#include <utility>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace wp::gx {

// Vector storage whose new elements are left uninitialized; every element is written right after it is added.
template <class T>
struct UninitializedAllocator : std::allocator<T> {
    template <class U>
    struct rebind {
        using other = UninitializedAllocator<U>;
    };
    template <class U>
    void construct(U* p) {
        ::new (static_cast<void*>(p)) U;
    }
    template <class U, class... Args>
    void construct(U* p, Args&&... args) {
        ::new (static_cast<void*>(p)) U(std::forward<Args>(args)...);
    }
};

struct ScreenVertex {
    float x;
    float y;
    float z;
    float w;
    float color[2][4];
    float uv[8][3];
};

const uint32_t* bp_registers();
const uint32_t* konst_registers();
const uint32_t* xf_registers();

}

namespace wp::gx::render {

struct CopyFilter {
    uint32_t coefficients[3] = {0, 64, 0};
    float gamma = 1.0f;
    bool clamp_top = true;
    bool clamp_bottom = true;
};

bool guest_range_valid(uint32_t address, size_t size);
void take_statistics(uint32_t& batches, uint32_t& vertices, double& seconds);
void take_copy_statistics(uint32_t& write_backs, double& wait_seconds);

const char* api_name();
// Compiles to disk the shaders that the game is known to use, and prints its progress. Needs no window.
void prepare_shaders();
void draw(const ScreenVertex* vertices, uint32_t count);
void draw_indexed(const ScreenVertex* vertices, uint32_t count, const uint32_t* indices, uint32_t index_count);
void finish_copies();
void poll_copies();
bool copies_pending();
void copy_to_framebuffer(int x, int y, int width, int height, bool depth, const CopyFilter& filter);
bool present_frame(void* window, double aspect);
double composed_aspect(void* window, double aspect);
bool read_frame(std::vector<uint32_t>& pixels, uint32_t& width, uint32_t& height);
void dump_copies(const char* prefix);
void copy_to_texture(uint32_t address, uint32_t stride, int x, int y, int width, int height, bool half, uint32_t format, bool intensity, bool depth, bool alpha,
                     const CopyFilter& filter);
void invalidate_textures();
void load_tlut(uint32_t address, uint32_t tmem_offset, uint32_t bytes);
void clear(int x, int y, int width, int height);

}
