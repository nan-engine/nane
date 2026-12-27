#pragma once

#include "project_surface.hpp"
#include <glm/vec4.hpp>
#include <algorithm>
#include <numeric>
#include <vector>

namespace nane {

// A project owns the tessellation. This mirror only tracks which source
// rectangles affect each workgroup, its output ownership and culling bounds.
class SurfaceComputeState {
public:
    struct Push {
        glm::vec2 corner;
        float spacing;
        unsigned width,block,across,vertices,indices;
        std::array<unsigned,16> parameters;
    };
    struct Box { glm::vec4 center,extent; };
    static_assert(sizeof(Push)==96 && offsetof(Push,parameters)==32 && sizeof(Box)==32);
    [[nodiscard]] explicit operator bool() const noexcept { return push_.block!=0; }
    [[nodiscard]] const Push& push() const noexcept { return push_; }
    [[nodiscard]] unsigned count() const noexcept { return static_cast<unsigned>(ranges_.size()); }
    [[nodiscard]] std::span<const SurfaceAllocation> ranges() const noexcept {return ranges_;}
    [[nodiscard]] std::span<const Box> boxes() const noexcept {return bounds_;}
    [[nodiscard]] bool matches(const SurfaceCompute& g) const noexcept {
        return g.block==push_.block && unsigned(g.grid.width)==push_.width &&
               g.vertices==push_.vertices && g.indices==push_.indices;
    }
    // Width, pitch and rectangles have been validated by SurfaceStream.
    bool configure(const SurfaceCompute& g) {
        const auto width=static_cast<unsigned>(g.grid.width);
        if (!g.block || g.block>UniformSnowGrid::max_width || !g.vertices || !g.indices ||
            g.vertices>SurfaceCompute::vertex_limit || g.indices>SurfaceCompute::index_limit) return false;
        const auto across=(width-2)/g.block+1;
        const auto size=across*across;
        if (size>SurfaceCompute::block_limit) return false;
        ranges_.resize(size);
        bounds_.resize(size);
        revisions_.resize(size);
        order_.resize(size);
        push_={g.grid.corner,g.grid.spacing,width,g.block,across,g.vertices,g.indices,g.parameters};
        if (g.allocations.empty()) {
            const unsigned v=g.vertices/size, t=g.indices/size;
            if (v<3 || t<3) return false;
            for (unsigned i=0;i<size;++i) ranges_[i]={i*v,i*t,v,t};
        }
        return true;
    }
    // No functional state changes until both address spaces pass validation.
    bool update(const SurfaceCompute& g,bool full,std::uint64_t revision) noexcept {
        if (!(g.bounds_margin>=0.F && g.bounds_margin<=100000.F) || g.halo>UniformSnowGrid::max_width) return false;
        if (!g.allocations.empty() && (!ranges_.front().vertices || !std::ranges::equal(g.allocations,ranges_))) {
            if (g.allocations.size()!=count()) return false;
            for (const auto& r:g.allocations)
                if (r.vertices<3 || r.indices<3 || r.vertices>g.vertices || r.indices>g.indices ||
                    r.first_vertex>g.vertices-r.vertices || r.first_index>g.indices-r.indices) return false;
            const auto disjoint=[&](auto start,auto length) {
                std::iota(order_.begin(),order_.end(),0U);
                std::sort(order_.begin(),order_.end(),[&](unsigned a,unsigned b) {
                    return g.allocations[a].*start < g.allocations[b].*start;
                });
                unsigned end=0;
                for (auto id:order_) {
                    const auto& r=g.allocations[id];
                    if (r.*start<end) return false;
                    end=r.*start+r.*length;
                }
                return true;
            };
            if (!disjoint(&SurfaceAllocation::first_vertex,&SurfaceAllocation::vertices) ||
                !disjoint(&SurfaceAllocation::first_index,&SurfaceAllocation::indices)) return false;
            for (unsigned i=0;i<count();++i) if (ranges_[i]!=g.allocations[i]) {
                ranges_[i]=g.allocations[i];
                revisions_[i]=revision;
            }
        }
        const bool rebuild=full || push_.parameters!=g.parameters || halo_!=g.halo || margin_!=g.bounds_margin;
        push_.parameters=g.parameters;
        push_.corner=g.grid.corner;
        push_.spacing=g.grid.spacing;
        halo_=g.halo;
        margin_=g.bounds_margin;
        if (rebuild) {
            std::ranges::fill(revisions_,revision);
        } else {
            // Both blocks own a vertex on a shared boundary, including with a zero halo.
            const auto low=[&](int p) {return unsigned(std::max(0,p-1-int(halo_)))/push_.block;};
            const auto high=[&](int p) {return std::min(push_.across-1,(unsigned(p)+halo_)/push_.block);};
            for (const auto& r:g.grid.rects) {
                const unsigned x0=low(r.x),x1=high(r.x+r.width-1),z1=high(r.z+r.height-1);
                for (unsigned z=low(r.z);z<=z1;++z)
                    std::fill_n(revisions_.begin()+std::size_t{z}*push_.across+x0,x1-x0+1,revision);
            }
        }
        return true;
    }
    void refresh(std::span<const SnowPrint> samples,std::uint64_t revision) noexcept {
        const auto& p=push_;
        for (unsigned id=0;id<count();++id) {
            if (revisions_[id]!=revision) continue;
            const auto x=id%p.across*p.block,z=id/p.across*p.block;
            const auto right=std::min(x+p.block,p.width-1),bottom=std::min(z+p.block,p.width-1);
            float lo=100000.F,hi=-100000.F;
            for (auto j=z;j<=bottom;++j) for (auto i=x;i<=right;++i) {
                const float h=samples[std::size_t{j}*p.width+i].height;
                lo=std::min(lo,h); hi=std::max(hi,h);
            }
            const glm::vec3 a{p.corner.x+x*p.spacing,lo,p.corner.y-bottom*p.spacing};
            const glm::vec3 b{p.corner.x+right*p.spacing,hi,p.corner.y-z*p.spacing};
            bounds_[id]={glm::vec4((a+b)*.5F,0),glm::vec4((b-a)*.5F+margin_+.03125F,0)};
        }
    }
    [[nodiscard]] bool changed_after(std::uint64_t revision) const noexcept {
        return std::ranges::any_of(revisions_,[=](auto value){return value>revision;});
    }
    [[nodiscard]] unsigned jobs_since(std::uint64_t since,std::span<unsigned> out) const noexcept {
        unsigned n=0;
        for (unsigned i=0;i<count();++i) if (revisions_[i]>since) out[n++]=i;
        return n;
    }
private:
    Push push_{};
    unsigned halo_{};
    float margin_{};
    std::vector<SurfaceAllocation> ranges_;
    std::vector<Box> bounds_;
    std::vector<std::uint64_t> revisions_;
    std::vector<unsigned> order_;
};
} // namespace nane
