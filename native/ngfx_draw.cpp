// The ngfx layer's pipelines, passes, draws and dispatches, and the barriers
// the layer records around them: the frame boundary, a target drawn into
// twice, the program's own (ngfx_barrier), and
// GOOSE_NGFX_SYNC=full's (docs/design.md, "Synchronization").

#include "ngfx_gpu.hpp"

#include "ngfx_mips_code.h"

namespace ngfx {

namespace {

BlendState blend_state(int32 mode)
{
    BlendState b{.enabled = mode != NGFX_BLEND_NONE};
    switch (mode)
    {
    case NGFX_BLEND_ALPHA:
        b.color = {.source = BlendFactor::source_alpha, .destination = BlendFactor::one_minus_source_alpha};
        b.alpha = {.source = BlendFactor::one, .destination = BlendFactor::one_minus_source_alpha};
        break;
    case NGFX_BLEND_ADD:
        b.color = {.source = BlendFactor::source_alpha, .destination = BlendFactor::one};
        b.alpha = {.source = BlendFactor::zero, .destination = BlendFactor::one};
        break;
    case NGFX_BLEND_PREMULTIPLIED:
        b.color = {.source = BlendFactor::one, .destination = BlendFactor::one_minus_source_alpha};
        b.alpha = {.source = BlendFactor::one, .destination = BlendFactor::one_minus_source_alpha};
        break;
    case NGFX_BLEND_MULTIPLY:
        b.color = {.source = BlendFactor::destination_color, .destination = BlendFactor::zero};
        b.alpha = {.source = BlendFactor::zero, .destination = BlendFactor::one};
        break;
    default: break;
    }
    return b;
}

// NoGraphicsAPI culls by winding in its y-down clip space, which is the
// winding seen on the screen: front faces wind counterclockwise unless
// `clockwise`, and back faces are the others.
CullMode cull_mode(int32 cull, bool clockwise)
{
    if (cull == NGFX_CULL_NONE) return CullMode::none;
    const bool cull_cw = (cull == NGFX_CULL_BACK) != clockwise;
    return cull_cw ? CullMode::clockwise : CullMode::counter_clockwise;
}

PSO* pipeline_for(PipelineSlot* p, const Targets& t)
{
    for (const PipelineVariant& v : p->variants)
        if (v.targets == t) return v.pso;
    ColorTargetDesc colors[4];
    for (uint32 i = 0; i < t.count; ++i) colors[i] = {.format = t.color[i], .blend = blend_state(p->desc.blend)};
    const ByteSpan code(p->code.data(), p->code.size() * 4);
    PSO* pso = create_graphics_pso(g.device, {
        .vertex = {.code = code, .entry_point = p->vertex.c_str()},
        .fragment = {.code = code, .entry_point = p->fragment.c_str()},
        .color_targets = {colors, t.count},
        .depth_format = t.depth,
        .stencil_format = t.stencil,
        .rasterization = {.cull = cull_mode(p->desc.cull, p->desc.clockwise != 0),
                          .depth_bias_constant = p->desc.depth_bias,
                          .depth_bias_slope = p->desc.depth_bias_slope},
        .sample_count = t.samples,
    });
    if (!pso)
    {
        ngfx_fail("creating a pipeline for vertex %s and fragment %s: %s", p->vertex.c_str(), p->fragment.c_str(),
                  ngfx_error_text());
        return nullptr;
    }
    p->variants.push_back({.targets = t, .pso = pso});
    return pso;
}

// The formats of a pass's targets, checked as begin_pass and prepare take
// them. It looks the textures up without marking the screen used: a
// screen's instances share their formats.
bool targets_of(const ngfx_pass_desc& d, Targets* out, const char* what)
{
    Targets t{};
    uint32 width = 0, height = 0;
    for (uint32 i = 0; i < 4 && d.color[i].id; ++i)
    {
        TextureSlot* s = g.textures.get(d.color[i].id);
        if (!s) return false;
        if (!has(s->desc.usage, TextureUsage::color_attachment))
            return ngfx_misuse("%s: a color target made without COLOR_TARGET usage", what);
        if (i && s->desc.sample_count != t.samples) return ngfx_misuse("%s: color targets of different sample counts", what);
        t.color[i] = s->desc.format;
        t.samples = s->desc.sample_count;
        t.count = i + 1;
        width = s->desc.extent.x;
        height = s->desc.extent.y;
        if (!d.resolve[i].id) continue;
        TextureSlot* r = g.textures.get(d.resolve[i].id);
        if (!r) return false;
        if (s->desc.sample_count == 1) return ngfx_misuse("%s: a resolve for a color target of one sample", what);
        if (r->desc.sample_count != 1 || !has(r->desc.usage, TextureUsage::color_attachment) || r->desc.format != s->desc.format ||
            r->desc.extent.x != width || r->desc.extent.y != height)
            return ngfx_misuse("%s: a resolve is a COLOR_TARGET of one sample, with its target's format and size", what);
    }
    if (d.depth.id)
    {
        TextureSlot* s = g.textures.get(d.depth.id);
        if (!s) return false;
        if (!has(s->desc.usage, TextureUsage::depth_stencil_attachment))
            return ngfx_misuse("%s: a depth target made without DEPTH_TARGET usage", what);
        if (t.count && s->desc.sample_count != t.samples) return ngfx_misuse("%s: a depth target of another sample count", what);
        t.depth = s->desc.format;
        t.samples = s->desc.sample_count;
        if (get_texture_format_info(s->desc.format).stencil) t.stencil = s->desc.format;
        if (t.count && (s->desc.extent.x != width || s->desc.extent.y != height))
            return ngfx_misuse("%s: a depth target of %u x %u for color targets of %u x %u", what, s->desc.extent.x,
                               s->desc.extent.y, width, height);
    }
    if (!t.count && !d.depth.id) return ngfx_misuse("%s: no targets", what);
    *out = t;
    return true;
}

// Binds the pipeline for this pass's targets, and the depth state that goes
// with it (begin_render_pass resets it), at the first draw after a bind or
// begin_pass, both of which clear bound_pso.
bool bind_for_draw(const char* what)
{
    if (!g.in_pass) return ngfx_misuse("%s outside a pass: begin_pass first", what);
    if (!g.pipeline) return ngfx_misuse("%s with no pipeline bound", what);
    if (g.bound_pso) return true;
    PipelineSlot* p = g.pipelines.get(g.pipeline);
    if (!p) return false;
    PSO* pso = pipeline_for(p, g.pass_targets);
    if (!pso) return ngfx_misuse("%s: the pipeline cannot draw into this pass's targets: %s", what, ngfx_error_text());
    bind_pso(g.commands, pso);
    g.bound_pso = pso;
    set_depth_stencil(g.commands, {.depth_test = p->desc.depth_test != 0, .depth_write = p->desc.depth_write != 0,
                                   .depth_compare = compare_op(p->desc.depth_compare)});
    return true;
}

// The checks a draw_indexed or draw_indexed_indirect makes of its indices,
// past those of the range's own buffer.
bool check_indices(const char* what, uint64 indices, int64_t index_size)
{
    if (index_size != 2 && index_size != 4)
        return ngfx_misuse("%s: indices of %lld bytes, not 2 or 4", what, (long long)index_size);
    if (indices % uint64(index_size))
        return ngfx_misuse("%s: indices at %#llx, not aligned to their %lld bytes", what, (unsigned long long)indices,
                           (long long)index_size);
    return true;
}

// The arguments of `count` indirect commands of `size` bytes each, `stride`
// apart (0: packed): 4-byte aligned, as Vulkan requires, and as GPU memory.
bool indirect_arguments(const char* what, uint64 arguments, int64_t count, int64_t stride, uint32 size, GpuRange* out)
{
    if (!arguments || arguments % 4)
        return ngfx_misuse("%s: arguments at %#llx, not a 4-byte aligned address", what, (unsigned long long)arguments);
    if (stride == 0) stride = size;
    if (count < 0 || stride < size || stride % 4 || stride > (int64_t(1) << 20))
        return ngfx_misuse("%s: %lld commands %lld bytes apart, for commands of %u bytes", what, (long long)count,
                           (long long)stride, size);
    *out = {.gpu = reinterpret_cast<void*>(uintptr_t(arguments)),
            .size = count ? uint64(count - 1) * uint64(stride) + size : 0};
    return true;
}

// A root a draw or dispatch can't take: at an address not aligned to the
// device's root alignment (DeviceCaps::root_alignment, root_alignment()).
void misaligned_root(const char* what, uint64_t root)
{
    if (root % g.root_alignment)
        ngfx_misuse("%s: a root at %#llx is not aligned to the device's %llu bytes (root_alignment())", what,
                    (unsigned long long)root, (unsigned long long)g.root_alignment);
}

// The bound compute pipeline, for a dispatch between passes.
ComputeSlot* compute_for_dispatch(const char* what, uint64_t root)
{
    if (g.in_pass)
    {
        ngfx_misuse("%s inside a pass: dispatches go between passes", what);
        return nullptr;
    }
    ComputeSlot* c = g.compute ? g.computes.get(g.compute) : nullptr;
    if (!c)
    {
        if (!g.compute) ngfx_misuse("%s with no compute pipeline bound", what);
        return nullptr;
    }
    misaligned_root(what, root);
    return c;
}

void bind_for_dispatch(ComputeSlot* c)
{
    if (g.full_sync) full_sync_barrier(g.commands);
    if (g.bound_pso != c->pso)
    {
        bind_pso(g.commands, c->pso);
        g.bound_pso = c->pso;
    }
}

std::string entry_name(ngfx_bytes s)
{
    return std::string(reinterpret_cast<const char*>(s.data), s.len > 0 ? size_t(s.len) : 0);
}

// The one entry of `stage`, or the one named `name`.
const ngfx_blob_entry* find_entry(const std::vector<ngfx_blob_entry>& entries, uint32 stage, const std::string& name,
                                     const char* what, const char* stage_name)
{
    const ngfx_blob_entry* found = nullptr;
    int count = 0;
    for (const ngfx_blob_entry& e : entries)
    {
        if (e.stage != stage) continue;
        if (!name.empty() && name != e.name) continue;
        found = &e;
        ++count;
    }
    if (!found)
    {
        if (name.empty()) ngfx_misuse("%s: the shader has no %s entry point", what, stage_name);
        else ngfx_misuse("%s: the shader has no %s entry point named %s", what, stage_name, name.c_str());
        return nullptr;
    }
    if (count > 1)
    {
        ngfx_misuse("%s: the shader has %d %s entry points; name the one to use", what, count, stage_name);
        return nullptr;
    }
    return found;
}

} // namespace

bool read_blob(ngfx_bytes blob, const char* what, std::vector<uint32>* code, std::vector<ngfx_blob_entry>* entries)
{
    ngfx_blob_header h;
    if (blob.len < int64_t(sizeof h)) return ngfx_misuse("%s: not a shader from ngfx::slang", what);
    memcpy(&h, blob.data, sizeof h);
    if (h.magic != NGFX_BLOB_MAGIC || h.version != NGFX_BLOB_VERSION ||
        uint64(h.metallib_offset) + h.metallib_size > uint64(blob.len) ||
        uint64(h.spirv_offset) + h.spirv_size > uint64(blob.len) ||
        sizeof h + uint64(h.entry_count) * sizeof(ngfx_blob_entry) > uint64(blob.len))
        return ngfx_misuse("%s: not a shader from ngfx::slang", what);
    entries->resize(h.entry_count);
    memcpy(entries->data(), blob.data + sizeof h, h.entry_count * sizeof(ngfx_blob_entry));
#if defined(__APPLE__)
    const uint32 offset = h.metallib_offset, size = h.metallib_size;
    if (!size) return ngfx_fail("%s: the shader has no metallib (the program was compiled off a Mac)", what);
#else
    const uint32 offset = h.spirv_offset, size = h.spirv_size;
    if (!size) return ngfx_fail("%s: the shader has no SPIR-V", what);
#endif
    *code = aligned_words(blob.data + offset, size);
    return true;
}

void frame_boundary_barrier(CommandBuffer* commands)
{
    barrier(commands, Stage::fragment | Stage::color_output | Stage::depth_stencil_tests,
            Access::shader_read | Access::color_write | Access::depth_stencil_write,
            Stage::color_output | Stage::depth_stencil_tests, Access::color_write | Access::depth_stencil_write);
}

std::vector<uint32> aligned_words(const void* data, size_t size)
{
    std::vector<uint32> words((size + 3) / 4);
    memcpy(words.data(), data, size);
    return words;
}

void release_pipelines()
{
    g.pipelines.each([](PipelineSlot& p) {
        for (const PipelineVariant& v : p.variants) destroy_pso(v.pso);
    });
    g.computes.each([](ComputeSlot& c) { destroy_pso(c.pso); });
    g.pipelines.clear();
    g.computes.clear();
}

void full_sync_barrier(CommandBuffer* commands)
{
    constexpr Access writes = Access::transfer_write | Access::shader_write | Access::color_write | Access::depth_stencil_write;
    constexpr Access all = writes | Access::transfer_read | Access::shader_read | Access::color_read |
                           Access::depth_stencil_read | Access::indirect_read | Access::index_read | Access::descriptor_read;
    barrier(commands, Stage::all_commands, writes, Stage::all_commands, all);
}

void barriers_before_readback()
{
    CommandBuffer* commands = frame_commands();
    // Whatever wrote what is read: a pass (tests/texture_alias_test.cpp), a
    // dispatch (tests/root_data_test.cpp) or an upload
    // (tests/texture_copy_test.cpp), each with its own recorded barrier.
    barrier(commands, Stage::color_output, Access::color_write, Stage::transfer, Access::transfer_read);
    barrier(commands, Stage::compute, Access::shader_write, Stage::transfer, Access::transfer_read);
    barrier(commands, Stage::transfer, Access::transfer_write, Stage::transfer, Access::transfer_read);
}

void barriers_after_texture_readback()
{
    // tests/metal_backend_test.cpp: the copy's reads before the target is
    // drawn into again.
    barrier(frame_commands(), Stage::transfer, Access::transfer_read, Stage::color_output, Access::color_write);
}

} // namespace ngfx

using namespace ngfx;

extern "C" {

ngfx_pipeline ngfx_create_pipeline(ngfx_bytes shader, ngfx_bytes vertex, ngfx_bytes fragment,
                                         const ngfx_pipeline_desc* desc)
{
    ngfx_pipeline h{0};
    if (!ngfx_need_device("pipeline")) return h;
    const ngfx_pipeline_desc& d = *desc;
    if (uint32(d.cull) > 2 || uint32(d.blend) > 4 || uint32(d.depth_compare) > 8)
    {
        ngfx_misuse("a PipelineDesc with a cull, blend or compare that is not one of the constants");
        return h;
    }
    PipelineSlot fresh{};
    std::vector<ngfx_blob_entry> entries;
    if (!read_blob(shader, "pipeline", &fresh.code, &entries)) return h;
    const ngfx_blob_entry* vs = find_entry(entries, NGFX_BLOB_STAGE_VERTEX, entry_name(vertex), "pipeline", "vertex");
    const ngfx_blob_entry* fs = find_entry(entries, NGFX_BLOB_STAGE_FRAGMENT, entry_name(fragment), "pipeline", "fragment");
    if (!vs || !fs) return h;
    fresh.vertex = vs->name;
    fresh.fragment = fs->name;
    fresh.desc = d;
    PipelineSlot* p = g.pipelines.add(h.id);
    if (p) *p = std::move(fresh);
    return h;
}

void ngfx_release_pipeline(ngfx_pipeline handle)
{
    if (!ngfx_need_device("release_pipeline")) return;
    PipelineSlot* p = g.pipelines.get(handle.id);
    if (!p) return;
    if (g.pipeline == handle.id) g.pipeline = 0;
    for (const PipelineVariant& v : p->variants)
        defer_release([](void* pso) { destroy_pso(static_cast<PSO*>(pso)); }, v.pso);
    g.pipelines.remove(handle.id);
}

ngfx_compute_pipeline ngfx_create_compute_pipeline(ngfx_bytes shader, ngfx_bytes entry)
{
    ngfx_compute_pipeline h{0};
    if (!ngfx_need_device("compute_pipeline")) return h;
    std::vector<uint32> code;
    std::vector<ngfx_blob_entry> entries;
    if (!read_blob(shader, "compute_pipeline", &code, &entries)) return h;
    const ngfx_blob_entry* cs = find_entry(entries, NGFX_BLOB_STAGE_COMPUTE, entry_name(entry), "compute_pipeline", "compute");
    if (!cs) return h;
    // Metal needs the numthreads the blob recorded.
    PSO* pso = create_compute_pso(g.device, {.code = ByteSpan(code.data(), code.size() * 4), .entry_point = cs->name,
                                             .threadgroup_size = {.x = cs->threadgroup[0], .y = cs->threadgroup[1],
                                                                  .z = cs->threadgroup[2]}});
    if (!pso)
    {
        ngfx_fail("creating a compute pipeline for %s: %s", cs->name, ngfx_error_text());
        return h;
    }
    ComputeSlot* c = g.computes.add(h.id);
    if (c) c->pso = pso;
    return h;
}

ngfx_compute_pipeline ngfx_mip_pipeline(void)
{
    if (!ngfx_need_device("generate_mips")) return {0};
    if (g.computes.find(g.mip_pipeline.id)) return g.mip_pipeline;
    // ngfx_mips.slang's numthreads.
    constexpr uint32x3 mip_threadgroup = {.x = 8, .y = 8, .z = 1};
    const std::vector<uint32> words = aligned_words(ngfx_mips_code, sizeof ngfx_mips_code);
    PSO* pso = create_compute_pso(g.device, {.code = ByteSpan(words.data(), sizeof ngfx_mips_code), .entry_point = "downsample",
                                             .threadgroup_size = mip_threadgroup});
    if (!pso)
    {
        ngfx_fail("creating generate_mips' pipeline: %s", ngfx_error_text());
        return {0};
    }
    ComputeSlot* c = g.computes.add(g.mip_pipeline.id);
    if (c) c->pso = pso;
    return g.mip_pipeline;
}

void ngfx_release_compute_pipeline(ngfx_compute_pipeline handle)
{
    if (!ngfx_need_device("release_compute_pipeline")) return;
    ComputeSlot* c = g.computes.get(handle.id);
    if (!c) return;
    if (g.compute == handle.id) g.compute = 0;
    defer_release([](void* pso) { destroy_pso(static_cast<PSO*>(pso)); }, c->pso);
    g.computes.remove(handle.id);
}

uint8_t ngfx_begin_pass(const ngfx_pass_desc* desc)
{
    if (!ngfx_need_device("begin_pass")) return 0;
    g.worked = true;
    if (g.in_pass) return ngfx_misuse("begin_pass inside a pass: end_pass first");
    const ngfx_pass_desc& d = *desc;
    Targets t{};
    if (!targets_of(d, &t, "begin_pass")) return 0;
    ColorAttachment colors[4];
    uint32 width = 0, height = 0;
    for (uint32 i = 0; i < t.count; ++i)
    {
        TextureSlot* s = g.textures.get(d.color[i].id);
        const bool window = g.windowed && d.color[i].id == g.screen.id;
        RenderView* view = window ? screen_view() : render_view(s, uint32(d.mip), uint32(d.layer));
        if (!view) return ngfx_fail("begin_pass: creating a render view");
        const bool transient = has(s->desc.usage, TextureUsage::transient);
        if (transient && !d.clear_color) return ngfx_misuse("begin_pass: a TRANSIENT target is cleared, never loaded");
        RenderView* resolve = nullptr;
        if (d.resolve[i].id)
        {
            const bool window_resolve = g.windowed && d.resolve[i].id == g.screen.id;
            resolve = window_resolve ? screen_view() : render_view(texture_slot(d.resolve[i]), uint32(d.mip), uint32(d.layer));
            if (!resolve) return ngfx_fail("begin_pass: creating a render view");
        }
        colors[i] = {.render_view = view, .load = d.clear_color ? LoadOp::clear : LoadOp::load,
                     .store = transient ? StoreOp::discard : StoreOp::store,
                     .clear = {.x = d.color_value.x, .y = d.color_value.y, .z = d.color_value.z, .w = d.color_value.w},
                     .resolve_view = resolve};
        width = s->desc.extent.x;
        height = s->desc.extent.y;
    }
    DepthAttachment depth{};
    StencilAttachment stencil{};
    if (d.depth.id)
    {
        TextureSlot* s = texture_slot(d.depth);
        RenderView* view = render_view(s, 0, 0);
        if (!view) return ngfx_fail("begin_pass: creating a render view");
        const bool transient = has(s->desc.usage, TextureUsage::transient);
        if (transient && !d.clear_depth) return ngfx_misuse("begin_pass: a TRANSIENT target is cleared, never loaded");
        const LoadOp load = d.clear_depth ? LoadOp::clear : LoadOp::load;
        const StoreOp store = transient ? StoreOp::discard : StoreOp::store;
        depth = {.render_view = view, .load = load, .store = store, .clear = d.depth_value};
        if (t.stencil != Format::undefined) stencil = {.render_view = view, .load = load, .store = store};
    }
    CommandBuffer* commands = frame_commands();
    if (g.full_sync) full_sync_barrier(commands);
    // Not a data hazard: without a barrier between render stages before each
    // pass, the M1 Pro's GPU could hang on macOS 26.3.1 (25D771280a), with
    // both vertex and tiling slots busy, while another process drew with
    // Metal. Any barrier with a render stage on both sides prevents it
    // (tasks/008). Off unless GOOSE_NGFX_PASS_BARRIER=1, as a later macOS may
    // not need it.
    if (g.pass_barrier)
        barrier(commands, Stage::vertex, Access::none, Stage::vertex | Stage::index_input, Access::none);
    // The barriers whose two sides the module sees: the targets, named here
    // and in earlier passes. What shaders read is the program's to order.
    uint32 targets[9];
    uint32 target_count = 0;
    for (uint32 i = 0; i < t.count; ++i) targets[target_count++] = d.color[i].id;
    for (uint32 i = 0; i < t.count; ++i)
        if (d.resolve[i].id) targets[target_count++] = d.resolve[i].id;
    if (d.depth.id) targets[target_count++] = d.depth.id;
    bool reused = false, fresh = true;
    for (uint32 i = 0; i < target_count; ++i)
    {
        for (uint32 w : g.written_targets) reused = reused || w == targets[i];
        fresh = fresh && fresh_target(targets[i]);
    }
    if (!g.frame_barrier && (!fresh || g.full_sync))
    {
        // The frame boundary, once a frame before its first pass that draws
        // into more than the window's image: the last frame's target writes
        // before this frame writes targets. It covers examples/cube's depth
        // barrier. The window's image needs none: acquiring it orders its
        // last use before this frame's (docs/design.md).
        frame_boundary_barrier(commands);
        g.frame_barrier = true;
        g.written_targets.clear();
    }
    else if (reused)
    {
        // A target an earlier pass drew into since the last of these: its
        // writes before this pass's (the same scopes, writes only).
        barrier(commands, Stage::color_output | Stage::depth_stencil_tests, Access::color_write | Access::depth_stencil_write,
                Stage::color_output | Stage::depth_stencil_tests, Access::color_write | Access::depth_stencil_write);
        g.written_targets.clear();
    }
    for (uint32 i = 0; i < target_count; ++i) g.written_targets.push_back(targets[i]);
    begin_render_pass(commands, {.colors = {colors, t.count}, .depth = depth, .stencil = stencil});
    g.in_pass = true;
    g.pass_targets = t;
    if (!t.count)
    {
        TextureSlot* s = texture_slot(d.depth);
        width = s->desc.extent.x;
        height = s->desc.extent.y;
    }
    g.pass_width = width >> d.mip ? width >> d.mip : 1;
    g.pass_height = height >> d.mip ? height >> d.mip : 1;
    g.bound_pso = nullptr;
    return 1;
}

uint8_t ngfx_prepare_pipeline(ngfx_pipeline handle, const ngfx_pass_desc* desc)
{
    if (!ngfx_need_device("prepare")) return 0;
    PipelineSlot* p = g.pipelines.get(handle.id);
    Targets t{};
    if (!p || !targets_of(*desc, &t, "prepare")) return 0;
    return pipeline_for(p, t) != nullptr;
}

void ngfx_end_pass(void)
{
    if (!ngfx_need_device("end_pass")) return;
    if (!g.in_pass)
    {
        ngfx_misuse("end_pass with no pass begun");
        return;
    }
    end_render_pass(g.commands);
    if (g.full_sync) full_sync_barrier(g.commands);
    g.in_pass = false;
    g.bound_pso = nullptr;
}

void ngfx_bind_pipeline(ngfx_pipeline p)
{
    if (!ngfx_need_device("bind")) return;
    if (!g.in_pass)
    {
        ngfx_misuse("bind(pipeline) outside a pass: begin_pass first");
        return;
    }
    if (g.pipelines.get(p.id) && p.id != g.pipeline)
    {
        g.pipeline = p.id;
        g.bound_pso = nullptr;
    }
}

void ngfx_bind_compute_pipeline(ngfx_compute_pipeline p)
{
    if (!ngfx_need_device("bind")) return;
    if (g.in_pass)
    {
        ngfx_misuse("bind(compute pipeline) inside a pass: dispatches go between passes");
        return;
    }
    if (g.computes.get(p.id)) g.compute = p.id;
}

void ngfx_viewport(float x, float y, float w, float h)
{
    if (!ngfx_need_device("viewport")) return;
    if (!g.in_pass)
    {
        ngfx_misuse("viewport outside a pass");
        return;
    }
    set_viewport(g.commands, {.x = x, .y = y, .width = w, .height = h});
}

void ngfx_scissor(int64_t x, int64_t y, int64_t w, int64_t h)
{
    if (!ngfx_need_device("scissor")) return;
    if (!g.in_pass)
    {
        ngfx_misuse("scissor outside a pass");
        return;
    }
    if (w == 0)
    {
        // The whole target: the pass's first color target (or its depth
        // target) at the pass's mip.
        x = y = 0;
        w = g.pass_width;
        h = g.pass_height;
    }
    if (x < 0 || y < 0 || w < 0 || h < 0)
    {
        ngfx_misuse("scissor %lld,%lld + %lld x %lld", (long long)x, (long long)y, (long long)w, (long long)h);
        return;
    }
    set_scissor(g.commands, {.x = int32(x), .y = int32(y), .width = uint32(w), .height = uint32(h)});
}

void ngfx_draw(uint64_t root, int64_t vertices, int64_t instances, int64_t first_vertex, int64_t first_instance)
{
    if (!ngfx_need_open("draw") || !bind_for_draw("draw")) return;
    misaligned_root("draw", root);
    if (vertices <= 0 || instances <= 0) return;
    draw(g.commands, reinterpret_cast<const void*>(uintptr_t(root)), uint32(vertices), uint32(instances),
         uint32(first_vertex), uint32(first_instance));
}

void ngfx_draw_indexed(uint64_t root, uint64_t indices, int64_t indices_size, int64_t index_size, int64_t count,
                       int64_t instances, int64_t first_index, int64_t vertex_offset, int64_t first_instance)
{
    if (!ngfx_need_open("draw_indexed") || !bind_for_draw("draw_indexed")) return;
    misaligned_root("draw_indexed", root);
    // A buffer's range of 0 has been reported already.
    if (!indices || !check_indices("draw_indexed", indices, index_size)) return;
    if (count <= 0 || instances <= 0) return;
    if (first_index < 0 || indices_size < 0 || uint64(first_index + count) * uint64(index_size) > uint64(indices_size))
    {
        ngfx_misuse("draw_indexed: %lld indices from %lld in a range of %lld bytes", (long long)count,
                    (long long)first_index, (long long)indices_size);
        return;
    }
    draw_indexed(g.commands, reinterpret_cast<const void*>(uintptr_t(root)),
                 {.gpu = reinterpret_cast<void*>(uintptr_t(indices)), .size = uint64(indices_size)},
                 index_size == 2 ? IndexType::uint16 : IndexType::uint32, uint32(count), uint32(instances),
                 uint32(first_index), int32(vertex_offset), uint32(first_instance));
}

void ngfx_draw_indirect(uint64_t root, uint64_t arguments, int64_t count, int64_t stride)
{
    if (!ngfx_need_open("draw_indirect") || !bind_for_draw("draw_indirect")) return;
    misaligned_root("draw_indirect", root);
    GpuRange args;
    if (!indirect_arguments("draw_indirect", arguments, count, stride, 16, &args) || !count) return;
    draw_indirect(g.commands, reinterpret_cast<const void*>(uintptr_t(root)), args, uint32(count), uint32(stride));
}

void ngfx_draw_indexed_indirect(uint64_t root, uint64_t indices, int64_t indices_size, int64_t index_size,
                                uint64_t arguments, int64_t count, int64_t stride)
{
    if (!ngfx_need_open("draw_indexed_indirect") || !bind_for_draw("draw_indexed_indirect")) return;
    misaligned_root("draw_indexed_indirect", root);
    if (!indices || !check_indices("draw_indexed_indirect", indices, index_size)) return;
    GpuRange args;
    if (!indirect_arguments("draw_indexed_indirect", arguments, count, stride, 20, &args) || !count) return;
    // The GPU reads the indices the arguments name, which the layer can't
    // check against the range.
    draw_indexed_indirect(g.commands, reinterpret_cast<const void*>(uintptr_t(root)),
                          {.gpu = reinterpret_cast<void*>(uintptr_t(indices)), .size = uint64(indices_size)},
                          index_size == 2 ? IndexType::uint16 : IndexType::uint32, args, uint32(count), uint32(stride));
}

void ngfx_dispatch(uint64_t root, int64_t x, int64_t y, int64_t z)
{
    if (!ngfx_need_device("dispatch")) return;
    g.worked = true;
    ComputeSlot* c = compute_for_dispatch("dispatch", root);
    if (!c || x <= 0 || y <= 0 || z <= 0) return;
    bind_for_dispatch(c);
    dispatch(g.commands, reinterpret_cast<const void*>(uintptr_t(root)), {.x = uint32(x), .y = uint32(y), .z = uint32(z)});
}

void ngfx_dispatch_indirect(uint64_t root, uint64_t arguments)
{
    if (!ngfx_need_device("dispatch_indirect")) return;
    g.worked = true;
    ComputeSlot* c = compute_for_dispatch("dispatch_indirect", root);
    GpuRange args;
    if (!c || !indirect_arguments("dispatch_indirect", arguments, 1, 0, 12, &args)) return;
    bind_for_dispatch(c);
    dispatch_indirect(g.commands, reinterpret_cast<const void*>(uintptr_t(root)), args);
}

void ngfx_barrier(int32_t before, int32_t after)
{
    if (!ngfx_need_device("barrier")) return;
    if (g.in_pass)
    {
        ngfx_misuse("barrier inside a pass: barriers go between passes and dispatches");
        return;
    }
    // A point is a Stage mask in bits 0-11 and an Access mask in bits 16-27.
    // host is the module's own (read-back), never a program's.
    constexpr uint32 stages = 0xfffu & ~uint32(Stage::host);
    constexpr uint32 accesses = 0xfffu & ~uint32(Access::host_read);
    for (int32_t point : {before, after})
    {
        const uint32 p = uint32(point);
        if ((p & ~(stages | (accesses << 16))) || !(p & stages))
        {
            ngfx_misuse("barrier(%d, %d): each side is STAGE_* | ACCESS_* constants, with at least one stage", before,
                        after);
            return;
        }
    }
    barrier(g.commands, Stage(uint32(before) & 0xfff), Access((uint32(before) >> 16) & 0xfff), Stage(uint32(after) & 0xfff),
            Access((uint32(after) >> 16) & 0xfff));
}

} // extern "C"
