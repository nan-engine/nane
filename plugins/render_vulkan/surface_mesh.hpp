#pragma once
#include "gpu_buffer.hpp"
#include "snow_surface.hpp"
#include "surface_visibility.hpp"

namespace nane {

inline void upload_surface_rectangle(GpuBuffer& input,std::span<VkBufferCopy> rows,
                                     const SurfaceStream& stream,SurfaceStream::Region r) {
    const auto samples=std::as_bytes(stream.samples());
    const int w=r.end_x-r.x,h=r.end_z-r.z,stride=stream.width();
    if (w==stride) {
        const auto row_bytes=stride*sizeof(SnowPrint);
        const auto start=r.z*row_bytes;
        input.write(samples.subspan(start,h*row_bytes),start);
    } else {
        for (int j=0;j<h;++j) {
            const auto offset=((std::size_t(r.z)+j)*stride+r.x)*sizeof(SnowPrint);
            rows[j]={offset,offset,w*sizeof(SnowPrint)};
        }
        input.write_ranges(samples,rows.first(h));
    }
}

// One instance per graphics frame. Only the owner of a completed frame can
// grow buffers, rewrite bindings or advance the upload revisions.
struct SurfaceMeshFrame {
    struct Push {
        glm::vec2 corner;
        float spacing;
        int width;
        SurfaceStream::Region region;
    };
    static_assert(sizeof(Push)==32 && offsetof(Push,region)==16);
    VkDescriptorSet set{};
    GpuBuffer input, vertices, order, order_upload, indirect;
    std::vector<VkBufferCopy> rows;
    std::uint64_t revision{}, topology{};
    static constexpr unsigned passes=5; // camera and four directional cascades
    using Draw=VkDrawIndexedIndirectCommand;
    std::vector<Draw> draws;
    std::vector<SurfaceClusters::Job> jobs;
    std::array<unsigned,passes> counts{};
    unsigned max_draws{};
    SurfaceVisibilityStats camera_stats{};

    void prepare(VulkanContext& context, const SurfaceStream& stream) {
        constexpr auto host=VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT;
        constexpr auto gpu=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        constexpr auto storage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        const bool grid=stream.width()!=0;
        const auto& clusters=stream.clusters();
        const auto bytes=grid ? stream.samples().size_bytes()+clusters.capacity()*sizeof(SurfaceClusters::Job)
                              : stream.vertices().size_bytes();
        const auto vertex_bytes=grid ? (stream.samples().size()+clusters.vertex_capacity())*sizeof(SurfaceVertex) : bytes;
        const auto index_bytes=stream.indices().size_bytes();
        const auto& limits=context.properties().limits;
        if (grid && (bytes>limits.maxStorageBufferRange || vertex_bytes>limits.maxStorageBufferRange))
            fatal("Surface grid exceeds the device storage buffer range.");
        if (input.size()<bytes)
            input.create(context,bytes,storage|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,gpu,host,"Surface stream input");
        if (vertices.size()<vertex_bytes)
            vertices.create(context,vertex_bytes,storage|VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            gpu,0,"Surface stream vertices");
        if (order.size()<index_bytes) {
            order.create(context,index_bytes,VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         gpu,0,"Surface strip patterns");
            order_upload.create(context,index_bytes,VK_BUFFER_USAGE_TRANSFER_SRC_BIT,VMA_MEMORY_USAGE_AUTO,host,
                                "Surface strip upload");
        }
        if (!grid && !stream.partitioned()) {
            rows.resize(SurfaceStream::history_limit);
            return;
        }
        rows.resize(grid?static_cast<std::size_t>(stream.width()):stream.slots().size());
        jobs.resize(clusters.capacity());
        // A refined cell may split one existing strip into two, plus its own patch.
        draws.resize(stream.sections().size()+2ULL*clusters.capacity());
        max_draws=context.multi_draw_indirect()?limits.maxDrawIndirectCount:0U;
        const auto command_bytes=passes*draws.size()*sizeof(Draw);
        if (max_draws && indirect.size()<command_bytes)
            indirect.create(context,command_bytes,VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                            VMA_MEMORY_USAGE_AUTO,host,"Visible surface sections");
        if (!grid) return;
        const std::array<VkDescriptorBufferInfo,2> info{{
            {input.handle(),0,bytes},{vertices.handle(),0,vertex_bytes}}};
        std::array<VkWriteDescriptorSet,2> writes{};
        for (unsigned i=0;i<writes.size();++i)
            writes[i]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,.dstBinding=i,.descriptorCount=1,
                       .descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&info[i]};
        vkUpdateDescriptorSets(context.device(),static_cast<unsigned>(writes.size()),writes.data(),0,nullptr);
    }

    // Catch up after any number of skipped edits. Each slot's vertex and
    // index streams have independent stamps. A removed slot has no draw.
    void upload_slots(VkCommandBuffer cmd,const SurfaceStream& stream,bool index) {
        const auto slots=stream.slots();
        const auto sections=stream.sections();
        unsigned count=0;
        for (std::size_t i=0;i<slots.size();++i) {
            const auto& s=slots[i];
            const auto& part=sections[i];
            if (!part.count || (index?s.index_revision:s.vertex_revision)<=revision) continue;
            const auto size=index?sizeof(unsigned):sizeof(SurfaceVertex);
            const auto first=(index?part.first:part.base)*size;
            rows[count++]={first,first,(index?part.count:s.vertices)*size};
        }
        if (!count) return;
        auto& staging=index?order_upload:input;
        const auto bytes=index?std::as_bytes(stream.indices()):std::as_bytes(stream.vertices());
        staging.write_ranges(bytes,std::span{rows}.first(count));
        vkCmdCopyBuffer(cmd,staging.handle(),index?order.handle():vertices.handle(),count,rows.data());
    }

    void record(VulkanContext& context,VkCommandBuffer cmd,const SnowSurface& snow,
                VkPipeline pipeline,VkPipelineLayout layout) {
        counts.fill(UINT32_MAX);
        const auto& stream=snow.stream();
        if (revision==stream.revision()) return;
        const bool grid=stream.width()!=0;
        const bool replace=topology!=stream.topology();
        if (replace) prepare(context,stream);
        if (replace && !stream.partitioned()) {
            const auto bytes=std::as_bytes(stream.indices());
            order_upload.write(bytes);
            const VkBufferCopy copy{0,0,bytes.size()};
            vkCmdCopyBuffer(cmd,order_upload.handle(),order.handle(),1,&copy);
        }
        if (grid) {
            const auto changes=stream.changed_since(revision);
            vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
            vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&set,0,nullptr);
            const auto samples=std::as_bytes(stream.samples());
            for (const auto& r:changes.ranges()) {
                const int w=r.end_x-r.x, h=r.end_z-r.z;
                const auto stride=stream.width();
                upload_surface_rectangle(input,rows,stream,r);
                const Push push{snow.tile_corner(),snow.tile_pitch(),stride,r};
                vkCmdPushConstants(cmd,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
                vkCmdDispatch(cmd,(w+7)/8,(h+7)/8,1);
            }
            const auto& clusters=stream.clusters();
            const auto count=clusters.jobs_since(revision,jobs);
            if (count) {
                input.write(std::as_bytes(std::span{jobs}.first(count)),samples.size());
                const auto step=static_cast<int>(clusters.stride());
                const auto factor=static_cast<int>(clusters.factor());
                const Push push{snow.tile_corner(),snow.tile_pitch(),stream.width(),{-1,step,factor,0}};
                vkCmdPushConstants(cmd,layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
                const auto patch_groups=(factor*step+8)/8;
                vkCmdDispatch(cmd,count,patch_groups,patch_groups);
            }
        } else if (stream.partitioned()) {
            upload_slots(cmd,stream,true);
            upload_slots(cmd,stream,false);
        } else {
            const auto changes=stream.changed_since(revision);
            unsigned count=0;
            for (const auto& r:changes.ranges()) {
                const auto offset=r.x*sizeof(SurfaceVertex);
                rows[count++]={offset,offset,(std::size_t(r.end_x)-r.x)*sizeof(SurfaceVertex)};
            }
            input.write_ranges(std::as_bytes(stream.vertices()),std::span{rows}.first(count));
            vkCmdCopyBuffer(cmd,input.handle(),vertices.handle(),count,rows.data());
        }
        // Mapped writes are flushed by GpuBuffer before submission. Only
        // device producers need a dependency before indexed vertex fetch.
        const VkMemoryBarrier2 sync{.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask=(grid?VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT:0) |
                          ((replace||!grid)?VK_PIPELINE_STAGE_2_COPY_BIT:0),
            .srcAccessMask=(grid?VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT:0) |
                           ((replace||!grid)?VK_ACCESS_2_TRANSFER_WRITE_BIT:0),
            .dstStageMask=VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
            .dstAccessMask=VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT|
                           ((replace||stream.partitioned())?VK_ACCESS_2_INDEX_READ_BIT:0)};
        const VkDependencyInfo dep{.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&sync};
        vkCmdPipelineBarrier2(cmd,&dep);
        revision=stream.revision();
        topology=stream.topology();
    }

    void draw(VkCommandBuffer cmd,const SurfaceStream& stream,const glm::mat4& matrix,unsigned pass,bool cull) {
        constexpr VkDeviceSize zero=0;
        const VkBuffer buffer=vertices.handle();
        vkCmdBindVertexBuffers(cmd,0,1,&buffer,&zero);
        vkCmdBindIndexBuffer(cmd,order.handle(),0,VK_INDEX_TYPE_UINT32);
        if (!stream.width() && !stream.partitioned()) {
            if (!pass) camera_stats={stream.triangles(),0,0,stream.triangles(),true,false};
            vkCmdDrawIndexed(cmd,static_cast<unsigned>(stream.indices().size()),1,0,0,0);
            return;
        }
        assert(pass<passes);
        const auto offset=sizeof(Draw)*draws.size()*pass;
        auto& count=counts[pass];
        if (count==UINT32_MAX || !max_draws) {
            const ViewFrustum frustum(matrix);
            count=0;
            const auto emit=[&](unsigned first,unsigned size,unsigned base) {
                assert(count<draws.size());
                if (!max_draws) vkCmdDrawIndexed(cmd,size,1,first,static_cast<int>(base),0);
                else draws[count++]={size,1,first,static_cast<int>(base),0};
            };
            const auto sections=stream.sections();
            unsigned submitted=0;
            for (unsigned i=0;i<sections.size();++i) {
                const auto& part=sections[i];
                if (!part.count || (cull && !frustum.intersects(part.bounds))) continue;
                if (!pass) submitted+=stream.section_faces(i);
                stream.clusters().draws(i,part.first,part.count,part.base,emit);
            }
            if (!pass) camera_stats={stream.triangles(),stream.triangles()-submitted,0,submitted,true,false};
            if (count) indirect.write(std::as_bytes(std::span{draws}.first(count)),offset);
        }
        // Reuse the camera list for depth, shading and selection.
        for (unsigned first=0;first<count;) {
            const auto batch=std::min(count-first,max_draws);
            vkCmdDrawIndexedIndirect(cmd,indirect.handle(),offset+first*sizeof(Draw),batch,sizeof(Draw));
            first+=batch;
        }
    }
};
} // namespace nane
