#pragma once

#include "project_surface.hpp"
#include "surface_clusters.hpp"
#include "surface_compute.hpp"
#include "scene_visibility.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <new>
#include <vector>

namespace nane {

// CPU mirror shared by preview and gameplay. Revisions belong to the source,
// never to a GPU slot. Either slot can catch up after skipping any number of frames.
class SurfaceStream {
public:
    struct Region {
        int x, z, end_x, end_z; // exclusive
        [[nodiscard]] bool touches(Region r) const noexcept {
            return x<=r.end_x && r.x<=end_x && z<=r.end_z && r.z<=end_z;
        }
    };
    static constexpr unsigned history_limit=256;
    struct Changes {
        std::array<Region,history_limit> regions;
        unsigned count{};
        void add(Region r) noexcept {
            // Dispatches must never write the same vertex without a barrier.
            for (unsigned i=0; i<count;) {
                const auto other=regions[i];
                if (!r.touches(other)) { ++i; continue; }
                r={std::min(r.x,other.x),std::min(r.z,other.z),
                   std::max(r.end_x,other.end_x),std::max(r.end_z,other.end_z)};
                regions[i]=regions[--count];
                i=0;
            }
            assert(count<history_limit);
            regions[count++]=r;
        }
        [[nodiscard]] std::span<const Region> ranges() const noexcept { return {regions.data(),count}; }
    };
    struct Section {
        unsigned first{}, count{}, base{};
        Bounds bounds{};
        unsigned faces{};
    };
    struct Slot {
        SurfaceReservation limit{};
        unsigned vertices{},faces{},next_faces{};
        std::uint64_t vertex_revision{},index_revision{};
        bool seen{};
    };
    [[nodiscard]] std::span<const Slot> slots() const noexcept { return slots_; }
    [[nodiscard]] bool partitioned() const noexcept { return !slots_.empty(); }
    // A section is a draw granularity, not a sampling rule. Shared boundary
    // vertices and four strip patterns cover even non-divisible grid sizes.
    static constexpr int block=SurfaceClusters::block;
    static constexpr unsigned section_limit=SurfaceClusters::section_limit;
    [[nodiscard]] const auto& clusters() const noexcept { return clusters_; }
    [[nodiscard]] const SurfaceComputeState& generator() const noexcept {return generator_;}
    void complete(std::uint64_t topology,std::uint64_t revision,unsigned triangles) noexcept {
        if (generator_ && topology==topology_ && revision>completed_) {
            completed_=revision;
            triangles_=triangles;
        }
    }
    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] unsigned triangles() const noexcept { return triangles_; }
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    [[nodiscard]] std::uint64_t topology() const noexcept { return topology_; }
    [[nodiscard]] std::span<const SnowPrint> samples() const noexcept { return samples_; }
    [[nodiscard]] std::span<const SurfaceVertex> vertices() const noexcept { return vertices_; }
    [[nodiscard]] std::span<const unsigned> indices() const noexcept { return indices_; }
    [[nodiscard]] std::span<const Section> sections() const noexcept { return sections_; }
    [[nodiscard]] unsigned section_faces(unsigned i) const noexcept {
        if (partitioned()) return slots_[i].faces;
        return sections_[i].faces+(clusters_.stride()?clusters_.extra_faces(i):0U);
    }
    [[nodiscard]] Changes changed_since(std::uint64_t since) const noexcept {
        Changes result{};
        if (since<full_revision_) {
            result.add(width_ ? Region{0,0,width_,width_} : Region{0,0,static_cast<int>(vertices_.size()),1});
        } else {
            for (unsigned i=0;i<history_size_;++i) {
                const auto& edit=history_[(next_+history_limit-1-i)%history_limit];
                if (edit.revision<=since) break;
                result.add(edit.region);
            }
        }
        return result;
    }

    // Caller has checked whether the current layout is still active.
    bool apply(const UniformSnowGrid& grid, bool same_layout,unsigned stride=0,unsigned capacity=0,unsigned factor=0,
               const SurfaceCompute* compute=nullptr) noexcept {
        const int n=grid.width;
        if (n<2 || n>UniformSnowGrid::max_width ||
            !(grid.spacing>=.02F && grid.spacing<=.50F &&
              std::abs(grid.corner.x)<=100000.F && std::abs(grid.corner.y)<=100000.F)) return false;
        const bool full=grid.rects.size()==1 && grid.rects[0].width==n && grid.rects[0].height==n;
        if (stride && (!capacity || capacity>SnowGridClusters::capacity_limit(stride,factor) ||
                       static_cast<unsigned>(n-1)%stride)) return false;
        const bool replace=compute ? !generator_ || !generator_.matches(*compute) :
            generator_ || width_!=n || stride!=clusters_.stride() || capacity!=clusters_.capacity() ||
            factor!=clusters_.factor();
        if ((!same_layout || replace) && !full) return false;
        for (const auto& r:grid.rects) {
            if (r.x<0 || r.z<0 || r.width<1 || r.height<1 || r.width>n-r.x || r.height>n-r.z ||
                r.samples.size()!=static_cast<std::size_t>(r.width)*r.height) return false;
            for (const auto& s:r.samples) if (!(std::abs(s.height)<=100000.F)) return false;
        }
        if (compute) {
            if (replace) {
                try {
                    samples_.reserve(std::size_t(n)*n);
                    SurfaceComputeState pending;
                    if (!pending.configure(*compute) || !pending.update(*compute,true,revision_+1)) return false;
                    generator_=std::move(pending);
                } catch (const std::bad_alloc&) { return false; }
                samples_.resize(std::size_t(n)*n);
                slots_.clear();
                sections_.clear();
                indices_.clear();
                clusters_={};
                triangles_=0;
                width_=n;
                ++topology_;
            } else {
                if (!generator_.update(*compute,full,revision_+1)) return false;
                if (grid.rects.empty() && !generator_.changed_after(revision_)) return true;
            }
        } else if (grid.rects.empty()) return true;
        else if (replace) {
            // All potentially throwing work precedes mutation. An origin move
            // at the same resolution never reallocates or replaces topology.
            try {
                samples_.reserve(static_cast<std::size_t>(n)*n);
                sections_.reserve(section_limit);
                indices_.reserve(4ULL*(2*block+3)*block+(stride?SurfaceClusters::pattern_limit:0U));
                SurfaceClusters pending;
                if (stride) {
                    pending.configure(n,stride,capacity,factor);
                    if (!pending.update(grid,{},revision_+1)) return false;
                }
                clusters_=std::move(pending);
                generator_={};
            } catch (const std::bad_alloc&) { return false; }
            samples_.resize(static_cast<std::size_t>(n)*n);
            slots_.clear();
            width_=n;
            make_strips();
            if (stride) clusters_.append_patterns(indices_);
            ++topology_;
        } else if (stride && !clusters_.update(grid,samples_,revision_+1)) return false;
        if (stride) triangles_=clusters_.triangles();
        ++revision_;
        if (full) {
            std::copy(grid.rects[0].samples.begin(),grid.rects[0].samples.end(),samples_.begin());
            mark_full();
        } else {
            for (const auto& r:grid.rects) {
                for (int row=0;row<r.height;++row) {
                    const auto src=r.samples.subspan(static_cast<std::size_t>(row)*r.width,r.width);
                    const auto dest=std::span{samples_}.subspan((std::size_t(r.z)+row)*n+r.x,r.width);
                    std::copy(src.begin(),src.end(),dest.begin());
                }
                mark({std::max(0,r.x-1),std::max(0,r.z-1),std::min(n,r.x+r.width+1),std::min(n,r.z+r.height+1)});
            }
        }
        if (compute) {
            generator_.refresh(samples_,revision_);
            return true;
        }
        std::array<bool,section_limit> touched{};
        const int across=(n-2)/block+1;
        if (!full) for (const auto& r:grid.rects) {
            // An edge sample also belongs to the section on its left/top.
            const int x1=std::min(n-2,r.x+r.width-1)/block;
            const int z1=std::min(n-2,r.z+r.height-1)/block;
            for (int j=std::max(0,r.z-1)/block;j<=z1;++j)
                for (int i=std::max(0,r.x-1)/block;i<=x1;++i) touched[std::size_t(j)*across+i]=true;
        }
        for (std::size_t s=0;s<sections_.size();++s) {
            if (!full && !touched[s]) continue;
            auto& section=sections_[s];
            const int x=static_cast<int>(section.base)%n, z=static_cast<int>(section.base)/n;
            const int right=std::min(n-1,x+block), bottom=std::min(n-1,z+block);
            float lo=100000.F, hi=-100000.F;
            for (int j=z;j<=bottom;++j) for (int i=x;i<=right;++i) {
                const float h=samples_[std::size_t(j)*n+i].height;
                lo=std::min(lo,h);
                hi=std::max(hi,h);
            }
            const glm::vec3 a{grid.corner.x+x*grid.spacing,lo,grid.corner.y-bottom*grid.spacing};
            const glm::vec3 b{grid.corner.x+right*grid.spacing,hi,grid.corner.y-z*grid.spacing};
            // Cover rounding of both world-space endpoints at large coordinates.
            section.bounds={(a+b)*.5F,(b-a)*.5F+.03125F};
        }
        return true;
    }

    // Slots are independent allocations in one pair of buffers. Stage and
    // validate the entire transaction before replacing any live geometry.
    bool apply(const SurfaceGeometry& update,bool active) noexcept {
        const bool replace=!update.layout.empty();
        if ((!replace && !active) || update.layout.size()>SurfaceGeometry::slot_limit) return false;
        if (!replace && update.changes.empty()) return true;
        std::vector<Slot> next;
        std::size_t vertices=0,indices=0;
        if (replace) {
            for (const auto& r:update.layout) {
                if (r.vertices<3 || r.indices<3 || !(r.bounds_margin>=0 && r.bounds_margin<=100000.F) ||
                    r.vertices>SurfaceMesh::vertex_limit-vertices || r.indices>SurfaceMesh::index_limit-indices)
                    return false;
                vertices+=r.vertices;
                indices+=r.indices;
            }
            try {
                next.reserve(update.layout.size());
                for (const auto& r:update.layout) next.push_back({r});
            } catch (const std::bad_alloc&) {return false;}
        }
        auto& plan=replace?next:slots_;
        if (update.changes.size()>plan.size()) return false;
        for (auto& slot:plan) slot.seen=false;
        for (const auto& edit:update.changes) {
            if (edit.slot>=plan.size()) return false;
            auto& slot=plan[edit.slot];
            const auto& m=edit.mesh;
            if (slot.seen || m.vertices.size()>slot.limit.vertices || m.indices.size()>slot.limit.indices ||
                (!m.vertices.empty() && !m.updates.empty()) || !valid(m.vertices)) return false;
            slot.seen=true;
            const auto size=m.vertices.empty()?slot.vertices:m.vertices.size();
            for (const auto& r:m.updates)
                if (r.first>=size || r.vertices.empty() || r.vertices.size()>size-r.first || !valid(r.vertices))
                    return false;
            if (!m.indices.empty()) {
                slot.next_faces=strip_faces(m.indices,size);
                if (!slot.next_faces) return false;
            } else if (size!=slot.vertices) return false;
        }
        if (replace) {
            try {
                vertices_.reserve(vertices);
                indices_.reserve(indices);
                sections_.reserve(next.size());
            } catch (const std::bad_alloc&) {return false;}
            slots_.swap(next);
            vertices_.resize(vertices);
            indices_.resize(indices);
            sections_.clear();
            unsigned base=0,first=0;
            for (const auto& slot:slots_) {
                sections_.push_back({first,0,base});
                base+=slot.limit.vertices;
                first+=slot.limit.indices;
            }
            width_=0;
            triangles_=0;
            clusters_={};
            generator_={};
            ++topology_;
        }
        ++revision_;
        for (const auto& edit:update.changes) {
            const auto& m=edit.mesh;
            auto& slot=slots_[edit.slot];
            auto& section=sections_[edit.slot];
            if (m.indices.empty() && m.vertices.empty() && m.updates.empty()) {
                triangles_-=slot.faces;
                section.count=slot.faces=slot.vertices=0;
                continue;
            }
            if (!m.indices.empty()) {
                std::copy(m.indices.begin(),m.indices.end(),indices_.begin()+section.first);
                section.count=static_cast<unsigned>(m.indices.size());
                slot.index_revision=revision_;
                triangles_=triangles_-slot.faces+slot.next_faces;
                slot.faces=slot.next_faces;
            }
            if (m.vertices.empty() && m.updates.empty()) continue;
            if (!m.vertices.empty()) {
                std::copy(m.vertices.begin(),m.vertices.end(),vertices_.begin()+section.base);
                slot.vertices=static_cast<unsigned>(m.vertices.size());
            }
            for (const auto& r:m.updates)
                std::copy(r.vertices.begin(),r.vertices.end(),vertices_.begin()+section.base+r.first);
            slot.vertex_revision=revision_;
            glm::vec3 lo(100000.F),hi(-100000.F);
            for (const auto& v:std::span{vertices_}.subspan(section.base,slot.vertices)) {
                const glm::vec3 p{v.position[0],v.position[1],v.position[2]};
                lo=glm::min(lo,p);
                hi=glm::max(hi,p);
            }
            section.bounds={(hi+lo)*.5F,(hi-lo)*.5F+slot.limit.bounds_margin+.03125F};
        }
        mark_full();
        return true;
    }

    bool apply(const SurfaceMesh& mesh, bool active) noexcept {
        if (mesh.vertices.empty() && mesh.indices.empty()) {
            if (!active) return false;
            for (const auto& u:mesh.updates) {
                if (u.first>vertices_.size() || u.vertices.size()>vertices_.size()-u.first ||
                    u.vertices.empty() || !valid(u.vertices)) return false;
            }
            if (mesh.updates.empty()) return true;
            ++revision_;
            for (const auto& u:mesh.updates) {
                std::copy(u.vertices.begin(),u.vertices.end(),vertices_.begin()+u.first);
                extend_bounds(u.vertices);
                mark({static_cast<int>(u.first),0,static_cast<int>(u.first+u.vertices.size()),1});
            }
            return true;
        }
        if (!mesh.updates.empty() || mesh.vertices.size()>SurfaceMesh::vertex_limit ||
            mesh.indices.size()>SurfaceMesh::index_limit || !valid(mesh.vertices)) return false;
        const auto faces=strip_faces(mesh.indices,mesh.vertices.size());
        if (!faces) return false;
        try {
            vertices_.reserve(mesh.vertices.size());
            indices_.reserve(mesh.indices.size());
            sections_.reserve(1);
        } catch (const std::bad_alloc&) { return false; }
        vertices_.assign(mesh.vertices.begin(),mesh.vertices.end());
        indices_.assign(mesh.indices.begin(),mesh.indices.end());
        slots_.clear();
        sections_.clear();
        clusters_={};
        generator_={};
        width_=0;
        triangles_=faces;
        sections_.push_back({0,static_cast<unsigned>(indices_.size()),0,{},faces});
        low_=glm::vec3(100000.F);
        high_=glm::vec3(-100000.F);
        extend_bounds(vertices_);
        ++revision_;
        ++topology_;
        mark_full();
        return true;
    }

private:
    // Partial vertex changes may expand a single mesh. Keeping the old
    // extrema until replacement avoids scanning the whole mesh per edit.
    glm::vec3 low_{},high_{};
    void extend_bounds(std::span<const SurfaceVertex> vertices) noexcept {
        for (const auto& v:vertices) {
            const glm::vec3 p{v.position[0],v.position[1],v.position[2]};
            low_=glm::min(low_,p);
            high_=glm::max(high_,p);
        }
        sections_.front().bounds={(high_+low_)*.5F,(high_-low_)*.5F+.03125F};
    }
    static bool valid(std::span<const SurfaceVertex> vertices) noexcept {
        for (const auto& v:vertices) for (float p:v.position) if (!(std::abs(p)<=100000.F)) return false;
        return true;
    }
    static unsigned strip_faces(std::span<const unsigned> indices,std::size_t size) noexcept {
        unsigned faces=0,run=0;
        for (auto i:indices) {
            if (i==UINT32_MAX) {run=0;continue;}
            if (i>=size) return 0;
            if (++run>=3) ++faces;
        }
        return faces;
    }
    void make_strips() noexcept {
        indices_.clear();
        sections_.clear();
        const int cells=width_-1;
        const auto step=static_cast<int>(std::max(1U,clusters_.stride()));
        triangles_=2U*cells*cells;
        std::array<Section,4> patterns{};
        for (int z=0;z<cells;z+=block) for (int x=0;x<cells;x+=block) {
            const int w=std::min(block,cells-x), h=std::min(block,cells-z);
            auto& p=patterns[(w<block?1ULL:0ULL)+(h<block?2ULL:0ULL)];
            if (!p.count) {
                p.first=static_cast<unsigned>(indices_.size());
                for (int j=0;j<h;j+=step) {
                    if (j) indices_.push_back(UINT32_MAX);
                    for (int i=0;i<=w;i+=step) {
                        indices_.push_back((j+step)*width_+i);
                        indices_.push_back(j*width_+i);
                    }
                }
                p.count=static_cast<unsigned>(indices_.size())-p.first;
            }
            sections_.push_back({p.first,p.count,static_cast<unsigned>(z*width_+x),{},
                                 static_cast<unsigned>(2*(w/step)*(h/step))});
        }
    }
    void mark_full() noexcept {
        next_=history_size_=0;
        full_revision_=revision_;
    }
    void mark(Region r) noexcept {
        if (full_revision_==revision_) return;
        // Retire only the oldest change. A lagging consumer can always
        // recover from the CPU mirror without regenerating any indices.
        if (history_size_==history_limit) full_revision_=history_[next_].revision;
        else ++history_size_;
        history_[next_]={revision_,r};
        next_=(next_+1)%history_limit;
    }
    struct Edit { std::uint64_t revision; Region region; };
    std::array<Edit,history_limit> history_{};
    unsigned history_size_{},next_{},triangles_{};
    std::uint64_t revision_{},full_revision_{},topology_{};
    int width_{};
    SurfaceClusters clusters_;
    SurfaceComputeState generator_;
    std::uint64_t completed_{};
    std::vector<Slot> slots_;
    std::vector<SnowPrint> samples_;
    std::vector<SurfaceVertex> vertices_;
    std::vector<unsigned> indices_;
    std::vector<Section> sections_;
};
} // namespace nane
