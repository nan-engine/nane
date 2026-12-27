#pragma once
#include "project_surface.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <vector>

namespace nane {

// The project marks samples in world space. A render cluster owns a sorted
// list of the cells that replace parts of its regular triangle strip.
// None of this state depends on the view or on the current graphics frame.
class SurfaceClusters {
public:
    static constexpr int block=SnowGridClusters::block;
    static constexpr int max_blocks=(UniformSnowGrid::max_width-2)/block+1;
    static constexpr unsigned section_limit=max_blocks*max_blocks;
    struct Job { unsigned source,destination; };
    static_assert(sizeof(Job)==sizeof(SnowPrint));
    struct Pattern { unsigned first,count; };
    [[nodiscard]] unsigned stride() const noexcept { return spacing_; }
    [[nodiscard]] unsigned factor() const noexcept { return spacing_?(side_-1)/spacing_:0; }
    [[nodiscard]] unsigned capacity() const noexcept { return capacity_; }
    [[nodiscard]] unsigned vertex_capacity() const noexcept { return capacity_*side_*side_; }
    [[nodiscard]] unsigned active_count() const noexcept { return capacity_-static_cast<unsigned>(free_.size()); }
    [[nodiscard]] unsigned triangles() const noexcept { return triangles_; }
    [[nodiscard]] unsigned extra_faces(unsigned section) const noexcept { return extra_[section]; }

    // Called on a private candidate only. Memory usage is bounded by the
    // chosen layout and patch budget. No allocations on ordinary edits.
    void configure(int width,unsigned step,unsigned budget,unsigned factor) {
        width_=width;
        spacing_=step;
        capacity_=budget;
        side_=step*factor+1;
        cells_=(width-1)/step;
        across_=(width-2)/block+1;
        mask_.resize(std::size_t(width)*width);
        slots_.resize(std::size_t(cells_)*cells_);
        ordered_.resize(std::size_t(across_)*across_*per_section());
        free_.reserve(budget);
        for (unsigned i=budget;i>0;--i) free_.push_back(i-1);
    }

    bool update(const UniformSnowGrid& grid,std::span<const SnowPrint> old,std::uint64_t revision) noexcept {
        std::array<bool,section_limit> touched{};
        const auto edit_mask=[&](bool restore) {
            for (const auto& r:grid.rects) {
                for (int z=0;z<r.height;++z) {
                    const auto row=(std::size_t(r.z)+z)*width_+r.x;
                    for (int x=0;x<r.width;++x)
                        mask_[row+x]=restore && !old.empty()?old[row+x].detail:r.samples[std::size_t(z)*r.width+x].detail;
                }
                // One sample beyond a cell contributes to the Hermite tangent.
                for (int z=std::max(0,r.z-2)/block;z<=std::min(width_-2,r.z+r.height)/block;++z)
                    for (int x=std::max(0,r.x-2)/block;x<=std::min(width_-2,r.x+r.width)/block;++x)
                        touched[std::size_t(z)*across_+x]=true;
            }
        };
        edit_mask(false);
        unsigned total=active_count();
        const auto dirty_cells=[&](auto visit) {
            for (unsigned b=0;b<across_*across_;++b) {
                if (!touched[b]) continue;
                const unsigned x0=(b%across_)*block/spacing_, z0=(b/across_)*block/spacing_;
                for (unsigned z=z0;z<std::min(z0+block/spacing_,cells_);++z)
                    for (unsigned x=x0;x<std::min(x0+block/spacing_,cells_);++x)
                        visit(b,z*cells_+x);
            }
        };
        dirty_cells([&](unsigned,unsigned i) {
            auto& cell=slots_[i];
            cell.wanted=marked(i);
            if (cell.slot && !cell.wanted) --total;
            if (!cell.slot && cell.wanted) ++total;
        });
        if (total>capacity_) {
            // The live order, vertex ownership and input mirror have not changed.
            // A new layout is private and will simply be discarded.
            if (old.size()==mask_.size()) edit_mask(true);
            return false;
        }
        for (unsigned b=0;b<across_*across_;++b) if (touched[b]) counts_[b]=0;
        // Release retired slots before reusing them. Each GPU frame has its
        // own slot storage, protected by that frame's fence.
        dirty_cells([&](unsigned,unsigned i) {
            auto& cell=slots_[i];
            if (cell.slot && !cell.wanted) {
                free_.push_back(cell.slot-1);
                cell.slot=0;
            }
        });
        dirty_cells([&](unsigned b,unsigned i) {
            auto& cell=slots_[i];
            if (!cell.wanted) return;
            if (!cell.slot) {
                cell.slot=free_.back()+1;
                free_.pop_back();
            }
            cell.revision=revision;
            ordered_[std::size_t(b)*per_section()+counts_[b]++]=i;
        });

        // Only the rim facing an unrefined neighbour needs a long edge.
        // Both neighbours use the same corner positions, so there are no
        // T junctions and no duplicated bed under the finer patch.
        triangles_=2*cells_*cells_;
        extra_.fill(0);
        const unsigned q=side_-1;
        for (unsigned b=0;b<across_*across_;++b) for (std::size_t i:list(b)) {
            auto& cell=slots_[i];
            const auto x=i%cells_, z=i/cells_;
            const bool top=z && slots_[i-cells_].slot;
            const bool right=x+1<cells_ && slots_[i+1].slot;
            const bool bottom=z+1<cells_ && slots_[i+cells_].slot;
            const bool left=x && slots_[i-1].slot;
            cell.edges=top+2U*right+4U*bottom+8U*left;
            const auto added=2*q*q-2-(4U-top-right-bottom-left)*(q-1);
            extra_[b]+=added;
            triangles_+=added;
        }
        return true;
    }

    void append_patterns(std::vector<unsigned>& indices) noexcept {
        const unsigned q=side_-1;
        for (unsigned edges=0;edges<patterns_.size();++edges) {
            auto& p=patterns_[edges];
            p.first=static_cast<unsigned>(indices.size());
            // Interior strips. The four trapezoids cover the one-cell rim.
            for (unsigned z=1;z<q-1;++z) {
                for (unsigned x=1;x<q;++x) {
                    indices.push_back((z+1)*side_+x);
                    indices.push_back(z*side_+x);
                }
                indices.push_back(UINT32_MAX);
            }
            const auto tri=[&](unsigned a,unsigned b,unsigned c) {
                indices.push_back(a); indices.push_back(b); indices.push_back(c); indices.push_back(UINT32_MAX);
            };
            for (unsigned e=0;e<4;++e) {
                const auto at=[&](unsigned x,unsigned z) {
                    for (unsigned turn=0;turn<e;++turn) {const auto t=x; x=q-z; z=t;}
                    return z*side_+x;
                };
                const bool split=(edges&(1U<<e))!=0;
                if (!split) tri(at(0,0),at(q,0),at(q/2,1));
                else for (unsigned x=0;x<q;++x)
                    tri(at(x,0),at(x+1,0),at(std::max(x,1U),1));
                for (unsigned x=1;x<q-1;++x)
                    tri(at(split?x+1:(x<q/2?0:q),0),at(x+1,1),at(x,1));
            }
            p.count=static_cast<unsigned>(indices.size())-p.first;
        }
    }
    static constexpr unsigned pattern_limit=16*SnowGridClusters::max_segments*(2*SnowGridClusters::max_segments+35);

    [[nodiscard]] unsigned jobs_since(std::uint64_t since,std::span<Job> jobs) const noexcept {
        unsigned count=0;
        for (unsigned b=0;b<across_*across_;++b) for (auto i:list(b)) {
            const auto& cell=slots_[i];
            if (cell.revision<=since) continue;
            assert(count<jobs.size());
            jobs[count++]={((i/cells_)*width_+i%cells_)*spacing_,destination(cell.slot)};
        }
        return count;
    }

    template<class Emit>
    void draws(unsigned b,unsigned first,unsigned count,unsigned base,Emit emit) const {
        if (!spacing_ || !counts_[b]) {emit(first,count,base);return;}
        const auto left=(b%across_)*block/spacing_,top=(b/across_)*block/spacing_;
        const auto row=2*(std::min(block/spacing_,cells_-left)+1)+1;
        unsigned cursor=first;
        for (auto i:list(b)) {
            const auto& cell=slots_[i];
            // End one strip at the left pair and resume at the right pair.
            // Ranges that cross rows already contain a restart sentinel.
            const auto cut=first+(i/cells_-top)*row+2*(i%cells_-left)+2;
            if (cut-cursor>=4) emit(cursor,cut-cursor,base);
            cursor=cut;
            const auto p=patterns_[cell.edges];
            emit(p.first,p.count,destination(cell.slot));
        }
        if (first+count-cursor>=4) emit(cursor,first+count-cursor,base);
    }
private:
    struct Cell { std::uint64_t revision{}; unsigned slot{}; std::uint8_t edges{}; bool wanted{}; };
    [[nodiscard]] unsigned per_section() const noexcept {
        return (block/spacing_)*(block/spacing_);
    }
    [[nodiscard]] std::span<const unsigned> list(unsigned b) const noexcept {
        return std::span{ordered_}.subspan(std::size_t(b)*per_section(),counts_[b]);
    }
    [[nodiscard]] unsigned destination(unsigned slot) const noexcept {
        return unsigned(width_)*width_+(slot-1)*side_*side_;
    }
    [[nodiscard]] bool marked(unsigned i) const noexcept {
        const auto x=static_cast<int>((i%cells_)*spacing_), z=static_cast<int>((i/cells_)*spacing_);
        const int xmax=std::min(width_-1,x+static_cast<int>(spacing_)+1);
        const int zmax=std::min(width_-1,z+static_cast<int>(spacing_)+1);
        for (int j=std::max(0,z-1);j<=zmax;++j)
            for (int k=std::max(0,x-1);k<=xmax;++k)
                if (mask_[std::size_t(j)*width_+k]) return true;
        return false;
    }
    int width_{};
    unsigned spacing_{},capacity_{},side_{},cells_{},across_{},triangles_{};
    std::array<Pattern,16> patterns_{};
    std::array<unsigned,section_limit> counts_{};
    std::array<unsigned,section_limit> extra_{};
    std::vector<std::uint8_t> mask_;
    std::vector<Cell> slots_;
    std::vector<unsigned> ordered_,free_;
};
} // namespace nane
