#pragma once

#include "device_object.hpp"
#include "frame_context.hpp"
#include "surface_mesh.hpp"
#include <cstring>
#include <utility>

namespace nane {

struct SurfaceOcclusion {
    glm::mat4 previous_view{1.F};
    glm::vec4 params{},guard{};
};

struct SurfaceHistory {
    SurfaceOcclusion view{};
    VkDescriptorImageInfo image{};
    VkDescriptorBufferInfo patches{};
    HizHistoryMask scene_mask{};
    VkBuffer scene_uniform{}; // Observer, owned by the same in-flight frame.
    VkPipelineStageFlags2 scene_readers{};
    unsigned fixed{},moving{},patch_start{};
    std::uint64_t revision{},generation{};
};

// Persistent geometry has one graphics-queue owner. A new dispatch only
// replaces changed ranges after earlier draws have consumed them. Uploads,
// descriptors, commands and deferred buffer retirement belong to a frame.
class SurfaceTopology {
    static constexpr unsigned passes=5, counters=3, mask_start=counters+passes, header=mask_start+32;
    using Planes=std::array<std::array<glm::vec4,6>,passes>;
    struct View { Planes planes; SurfaceOcclusion occlusion; };
    static_assert(sizeof(View)==36*16 && offsetof(View,occlusion)==30*16);
    static_assert(sizeof(Planes)==30*16 && sizeof(VkDrawIndexedIndirectCommand)==5*4);
    static constexpr auto storage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    static constexpr auto gpu=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    static constexpr auto host=VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT;
    struct Frame {
        VkDescriptorSet set{},guard_set{};
        GpuBuffer field,ranges,dirty,visibility,commands,stats;
        std::array<GpuBuffer,3> retired;
        std::vector<unsigned> jobs;
        std::vector<VkBufferCopy> rows;
        std::vector<SurfaceComputeState::Box> boxes;
        std::vector<std::array<unsigned,2>> sections;
        std::vector<std::array<unsigned,4>> strips;
        std::uint64_t topology{},revision{};
        unsigned count{};
        bool pending{},hiz{},compact{},ready{};
        bool cached{},cached_frustum{};
        std::uint64_t cached_generation{};
        glm::mat4 cached_camera{1.F};
        SurfaceVisibilityStats result{};
    };
    DeviceObject<VkDescriptorSetLayout> bindings_;
    DeviceObject<VkPipelineLayout> layout_;
    DeviceObject<VkDescriptorPool> pool_;
    DeviceObject<VkPipeline> generate_,cull_,occlude_,protect_;
    GpuBuffer vertices_,indices_,counts_;
    std::array<Frame,max_frames_in_flight> frames_;
    std::uint64_t generated_{};
    std::vector<SurfaceComputeState::Box> previous_boxes_;
    unsigned batch_{};
    std::uint64_t completed_topology_{};
    SurfaceVisibilityStats completed_{};

    static void prepare_output(VulkanContext& context,Frame& f,std::size_t commands) {
        if (f.commands.size()<commands)
            f.commands.create(context,commands,storage|VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|
                              VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,gpu,0,"Project surface indirect lists");
        if (!f.stats) f.stats.create(context,counters*sizeof(unsigned),VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_HOST,VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT|VMA_ALLOCATION_CREATE_MAPPED_BIT,
            "Surface camera triangle counters");
    }

    static void upload_buffer(VulkanContext& context,GpuBuffer& buffer,std::size_t bytes,const char* name) {
        if (buffer.size()<bytes) buffer.create(context,bytes,storage,gpu,host,name);
    }

    void prepare(VulkanContext& context,Frame& f,const SurfaceStream& stream) {
        const auto& job=stream.generator();
        const auto& p=job.push();
        f.count=job.count();
        const auto grow=[&](GpuBuffer& buffer,std::size_t bytes,VkBufferUsageFlags flags,unsigned id,const char* name) {
            if (buffer.size()>=bytes) return;
            // The other in-flight set may still refer to the old allocation.
            // Its last use precedes this frame's submission on the same queue.
            GpuBuffer next;
            next.create(context,bytes,storage|flags,gpu,0,name);
            f.retired[id]=std::exchange(buffer,std::move(next));
        };
        const auto vb=p.vertices*sizeof(SurfaceVertex),ib=p.indices*sizeof(unsigned);
        const auto cb=f.count*2ULL*sizeof(unsigned);
        grow(vertices_,vb,VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,0,"Project surface vertex pool");
        grow(indices_,ib,VK_BUFFER_USAGE_INDEX_BUFFER_BIT,1,"Project surface index pool");
        grow(counts_,cb,0,2,"Project surface block counts");
        const auto field=stream.samples().size_bytes(),ranges=job.ranges().size_bytes();
        const auto dirty=f.count*sizeof(unsigned),visibility=sizeof(View)+2*job.boxes().size_bytes();
        upload_buffer(context,f.field,field,"Project surface height input");
        upload_buffer(context,f.ranges,ranges,"Project surface allocations");
        upload_buffer(context,f.dirty,dirty,"Project surface dirty blocks");
        upload_buffer(context,f.visibility,visibility,"Project surface visibility input");
        f.jobs.resize(f.count);
        f.boxes.resize(f.count);
        previous_boxes_.resize(f.count);
        f.rows.resize(p.width);
        const auto commands=header*sizeof(unsigned)+std::size_t{f.count}*passes*sizeof(VkDrawIndexedIndirectCommand);
        prepare_output(context,f,commands);
        const std::array<VkDescriptorBufferInfo,8> info{{
            {f.field.handle(),0,field},{vertices_.handle(),0,vb},{indices_.handle(),0,ib},{counts_.handle(),0,cb},
            {f.ranges.handle(),0,ranges},{f.dirty.handle(),0,dirty},{f.visibility.handle(),0,visibility},
            {f.commands.handle(),0,commands}}};
        std::array<VkWriteDescriptorSet,8> writes{};
        for (unsigned i=0;i<writes.size();++i)
            writes[i]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=f.set,.dstBinding=i,.descriptorCount=1,
                       .descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&info[i]};
        vkUpdateDescriptorSets(context.device(),static_cast<unsigned>(writes.size()),writes.data(),0,nullptr);
        f.topology=stream.topology();
        f.revision=0;
    }
    // Reuse the same visibility ABI for CPU-provided strips. Store one
    // bounds/count record per section, even when refinement splits a strip.
    static void prepare_strips(VulkanContext& context,Frame& f,const SurfaceStream& stream) {
        const auto parts=stream.sections().size();
        const auto capacity=parts+2ULL*stream.clusters().capacity();
        f.sections.resize(parts);
        f.boxes.resize(parts);
        f.strips.resize(capacity);
        const auto sizes=parts*sizeof(f.sections[0]),ranges=capacity*sizeof(f.strips[0]);
        const auto visibility=sizeof(View)+parts*sizeof(f.boxes[0]);
        const auto commands=header*sizeof(unsigned)+capacity*sizeof(VkDrawIndexedIndirectCommand);
        upload_buffer(context,f.field,sizes,"Surface section counts");
        upload_buffer(context,f.ranges,ranges,"Surface strip ranges");
        upload_buffer(context,f.visibility,visibility,"Surface section visibility input");
        prepare_output(context,f,commands);
        constexpr std::array bindings{3U,4U,6U,7U};
        const std::array<VkDescriptorBufferInfo,4> info{{
            {f.field.handle(),0,sizes},{f.ranges.handle(),0,ranges},
            {f.visibility.handle(),0,visibility},{f.commands.handle(),0,commands}}};
        std::array<VkWriteDescriptorSet,4> writes{};
        for (unsigned i=0;i<writes.size();++i)
            writes[i]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=f.set,.dstBinding=bindings[i],.descriptorCount=1,
                       .descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&info[i]};
        vkUpdateDescriptorSets(context.device(),static_cast<unsigned>(writes.size()),writes.data(),0,nullptr);
        f.topology=stream.topology();
        f.revision=0;
    }
    static void upload_strips(Frame& f,const SurfaceStream& stream) {
        f.count=0;
        for (unsigned i=0;i<f.sections.size();++i) {
            const auto& part=stream.sections()[i];
            f.boxes[i]={{part.bounds.center,0.F},{part.bounds.extent,0.F}};
            f.sections[i]={f.count,stream.section_faces(i)};
            if (!part.count) continue;
            stream.clusters().draws(i,part.first,part.count,part.base,[&](unsigned first,unsigned size,unsigned base) {
                assert(f.count<f.strips.size());
                f.strips[f.count++]={base,first,i,size};
            });
        }
        f.field.write(std::as_bytes(std::span{f.sections}));
        if (f.count) f.ranges.write(std::as_bytes(std::span{f.strips}.first(f.count)));
        f.visibility.write(std::as_bytes(std::span{f.boxes}),sizeof(View));
        f.revision=stream.revision();
    }
    static void barrier(VkCommandBuffer cmd,VkPipelineStageFlags2 from,VkAccessFlags2 writes,
                        VkPipelineStageFlags2 to,VkAccessFlags2 reads) {
        const VkMemoryBarrier2 sync{.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,.srcStageMask=from,.srcAccessMask=writes,
                                    .dstStageMask=to,.dstAccessMask=reads};
        const VkDependencyInfo dep{.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&sync};
        vkCmdPipelineBarrier2(cmd,&dep);
    }
public:
    [[nodiscard]] bool available() const noexcept {return generate_.get()!=VK_NULL_HANDLE;}
    [[nodiscard]] bool initialized() const noexcept {return cull_.get()!=VK_NULL_HANDLE;}
    [[nodiscard]] SurfaceVisibilityStats statistics(const SnowSurface& snow) const noexcept {
        return snow.streamed() && snow.stream().topology()==completed_topology_?completed_:SurfaceVisibilityStats{};
    }
    void init(VulkanContext& context,VkPipelineCache cache,VkShaderModule generator,VkShaderModule draw,
              VkShaderModule hiz,VkShaderModule guard) {
        const auto& limits=context.properties().limits;
        if (limits.maxPerStageDescriptorStorageBuffers<8 || limits.maxDescriptorSetStorageBuffers<8 ||
            limits.maxStorageBufferRange<(1U<<27)) return;
        const auto dev=context.device();
        constexpr auto type=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        batch_=context.multi_draw_indirect()?limits.maxDrawIndirectCount:1U;
        std::array<VkDescriptorSetLayoutBinding,9> bindings{};
        for (unsigned i=0;i<8;++i) bindings[i]={i,type,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
        constexpr auto sampler=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[8]={8,sampler,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
        const VkDescriptorSetLayoutCreateInfo b{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount=static_cast<unsigned>(bindings.size()),.pBindings=bindings.data()};
        VK_CHECK(vkCreateDescriptorSetLayout(dev,&b,nullptr,bindings_.put(dev,vkDestroyDescriptorSetLayout)));
        const auto set=bindings_.get();
        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(SurfaceComputeState::Push)};
        const VkPipelineLayoutCreateInfo l{.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount=1,.pSetLayouts=&set,.pushConstantRangeCount=1,.pPushConstantRanges=&range};
        VK_CHECK(vkCreatePipelineLayout(dev,&l,nullptr,layout_.put(dev,vkDestroyPipelineLayout)));
        const auto make=[&](VkShaderModule module,DeviceObject<VkPipeline>& pipeline,const char* name) {
            const VkComputePipelineCreateInfo p{.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,
                        .module=module,.pName="main"},.layout=layout_.get()};
            VK_CHECK(vkCreateComputePipelines(dev,cache,1,&p,nullptr,pipeline.put(dev,vkDestroyPipeline)));
            context.set_debug_name(VK_OBJECT_TYPE_PIPELINE,handle_value(pipeline.get()),name);
        };
        if (generator) make(generator,generate_,"Project surface topology");
        make(draw,cull_,"Surface block culling and indirect draws");
        make(hiz,occlude_,"Surface camera Hi-Z and indirect draws");
        make(guard,protect_,"Surface depth history invalidation");
        constexpr auto sets=2U*max_frames_in_flight;
        const VkDescriptorPoolSize sizes[]={{type,8U*sets},{sampler,sets}};
        const VkDescriptorPoolCreateInfo pool{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets=sets,.poolSizeCount=2,.pPoolSizes=sizes};
        VK_CHECK(vkCreateDescriptorPool(dev,&pool,nullptr,pool_.put(dev,vkDestroyDescriptorPool)));
        context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_POOL,handle_value(pool_.get()),"Surface topology pool");
        context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,handle_value(set),"Surface topology bindings");
        context.set_debug_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT,handle_value(layout_.get()),"Surface topology layout");
        for (auto& f:frames_) {
            const VkDescriptorSetAllocateInfo alloc{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool=pool_.get(),.descriptorSetCount=1,.pSetLayouts=&set};
            VK_CHECK(vkAllocateDescriptorSets(dev,&alloc,&f.set));
            VK_CHECK(vkAllocateDescriptorSets(dev,&alloc,&f.guard_set));
            context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,handle_value(f.set),"Surface topology frame");
            context.set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,handle_value(f.guard_set),"Surface history guards");
        }
    }

    // Only after waiting for the ordinary graphics fence. This statistic is
    // never used to size work, build commands, or decide what is visible.
    void collect(unsigned index,SnowSurface& snow,SurfaceMeshFrame& mesh) {
        auto& f=frames_[index];
        for (auto& old:f.retired) if (old) old.destroy();
        if (mesh.camera_stats.valid) {
            completed_topology_=mesh.topology;
            completed_=std::exchange(mesh.camera_stats,{});
        }
        if (!f.ready) return;
        if (f.pending) {
            std::array<unsigned,counters> totals{};
            const auto bytes=f.stats.read_completed_bytes(sizeof(totals));
            std::memcpy(totals.data(),bytes.data(),sizeof(totals));
            f.result={totals[0]+totals[1]+totals[2],totals[1],totals[2],totals[0],true,f.hiz};
            f.pending=false;
        }
        completed_topology_=f.topology;
        completed_=f.result;
        snow.completed_surface(f.topology,f.revision,completed_.generated);
        f.ready=false;
    }

private:
    void protect_history(VulkanContext& context,VkCommandBuffer cmd,Frame& f,const SurfaceHistory& history,
                         unsigned changed) {
        // These three bindings use a separate set. In particular, never
        // overwrite the generator's field descriptor after recording it.
        constexpr std::array bindings{0U,6U,7U};
        const VkDescriptorBufferInfo visibility{f.visibility.handle(),0,f.visibility.size()};
        const std::array<VkDescriptorBufferInfo,3> info{{
            history.patches.buffer?history.patches:visibility,visibility,{f.commands.handle(),0,f.commands.size()}}};
        std::array<VkWriteDescriptorSet,3> writes{};
        for (unsigned i=0;i<writes.size();++i)
            writes[i]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=f.guard_set,.dstBinding=bindings[i],
                       .descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&info[i]};
        vkUpdateDescriptorSets(context.device(),static_cast<unsigned>(writes.size()),writes.data(),0,nullptr);
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout_.get(),0,1,&f.guard_set,0,nullptr);
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,protect_.get());
        const std::array args{f.count,changed,history.fixed,history.moving,history.patch_start,
            history.patch_start+SnowPatch::fixed_limit*SnowPatch::count,SnowPatch::count};
        vkCmdPushConstants(cmd,layout_.get(),VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(args),args.data());
        vkCmdDispatch(cmd,(changed+history.fixed+history.moving+63)/64,1,1);
    }
public:
    void record(VulkanContext& context,VkCommandBuffer cmd,unsigned index,const SurfaceStream& stream,
                const glm::mat4& camera,std::span<const glm::mat4> shadows,unsigned shadow_mask,bool cull,
                const SurfaceHistory& history) {
        auto& f=frames_[index];
        const auto& job=stream.generator();
        f.hiz=history.image.imageView!=VK_NULL_HANDLE && initialized();
        if (!job && !f.hiz) return;
        if (!job) shadow_mask=0; // CPU strips have separate cascade lists.
        // A slot's command buffer survives its frame fence. The image handle
        // alone cannot identify a depth history because Hi-Z ping-pongs.
        const auto generation=f.hiz?history.generation:0;
        const bool masked=f.hiz && history.scene_mask!=HizHistoryMask{};
        if (!masked && !shadow_mask && f.cached && f.cached_generation==generation && f.cached_frustum==cull &&
            f.topology==stream.topology() && f.revision==stream.revision() && f.cached_camera==camera &&
            !history.fixed && !history.moving) {
            f.ready=true;
            return;
        }
        f.cached=false;
        if (f.topology!=stream.topology()) {
            if (job) prepare(context,f,stream);
            else prepare_strips(context,f,stream);
        }
        if (!job) {
            if (f.revision!=stream.revision()) upload_strips(f,stream);
            if (!f.count) return;
        } else if (f.revision!=stream.revision()) {
            const auto changes=stream.changed_since(f.revision);
            for (const auto& r:changes.ranges())
                upload_surface_rectangle(f.field,f.rows,stream,r);
            f.ranges.write(std::as_bytes(job.ranges()));
            f.visibility.write(std::as_bytes(job.boxes()),sizeof(View));
            f.revision=stream.revision();
        }
        const unsigned changed=!job || generated_==stream.revision()?0:job.jobs_since(generated_,f.jobs);
        if (job && (changed==f.count || generated_!=history.revision)) f.hiz=false;
        for (unsigned i=0;i<changed;++i) {
            const auto id=f.jobs[i];
            if (f.hiz) f.boxes[i]=previous_boxes_[id];
            previous_boxes_[id]=job.boxes()[id];
        }
        if (f.hiz) {
            if (changed) f.visibility.write(std::as_bytes(std::span{f.boxes}.first(changed)),
                                             sizeof(View)+job.boxes().size_bytes());
            const VkWriteDescriptorSet binding{.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=f.set,
                .dstBinding=8,.descriptorCount=1,.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo=&history.image};
            vkUpdateDescriptorSets(context.device(),1,&binding,0,nullptr);
        }
        constexpr auto compute=VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr auto input=VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
        constexpr auto vertex_reads=VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT|VK_ACCESS_2_INDEX_READ_BIT;
        constexpr auto read=VK_ACCESS_2_SHADER_STORAGE_READ_BIT,write=VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        constexpr auto clear=VK_PIPELINE_STAGE_2_CLEAR_BIT|VK_PIPELINE_STAGE_2_COPY_BIT;
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout_.get(),0,1,&f.set,0,nullptr);
        if (changed) {
            const auto& push=job.push();
            f.dirty.write(std::as_bytes(std::span{f.jobs}.first(changed)));
            if (generated_) barrier(cmd,input|compute,vertex_reads|read|write,compute,write);
            vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,generate_.get());
            vkCmdPushConstants(cmd,layout_.get(),VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(push),&push);
            vkCmdDispatch(cmd,changed,1,1);
            barrier(cmd,compute,write,input|compute,vertex_reads|read);
            generated_=stream.revision();
        }
        assert(shadows.size()<passes);
        View view{{},history.view};
        if (cull) view.planes[0]=ViewFrustum(camera).planes();
        unsigned pass_count=1,pass_ids=0;
        for (unsigned i=0;i<shadows.size();++i) {
            if (!(shadow_mask&(1U<<i))) continue;
            if (cull) view.planes[std::size_t{i}+1]=ViewFrustum(shadows[i]).planes();
            pass_ids|=(i+1)<<(4*pass_count);
            ++pass_count;
        }
        f.visibility.write(std::as_bytes(std::span{&view,1}));
        // Seed the same bitmap that the surface guard extends with atomic ORs.
        // Update and fill write disjoint ranges before the transfer barrier.
        vkCmdFillBuffer(cmd,f.commands.handle(),0,(masked?mask_start:header)*sizeof(unsigned),0);
        if (masked) vkCmdUpdateBuffer(cmd,f.commands.handle(),mask_start*sizeof(unsigned),
                                      sizeof(history.scene_mask),history.scene_mask.data());
        const bool protect=f.hiz && (changed || history.fixed || history.moving);
        const bool patches=protect && (history.fixed || history.moving);
        // Previous patch vertices are device local, owned by the graphics
        // queue while streaming. Finish reading them before any slot reuse.
        barrier(cmd,clear|(patches?compute:0),VK_ACCESS_2_TRANSFER_WRITE_BIT|(patches?write:0),compute,read|write);
        if (protect) {
            protect_history(context,cmd,f,history,changed);
            barrier(cmd,compute,write,compute,read|write);
            vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout_.get(),0,1,&f.set,0,nullptr);
        }
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,f.hiz?occlude_.get():cull_.get());
        f.compact=context.indirect_count() && f.count<=batch_;
        const std::array args{f.count,(cull?1U:0U)|(f.compact?2U:0U)|(job?0U:4U)|((protect||masked)?8U:0U),pass_ids};
        vkCmdPushConstants(cmd,layout_.get(),VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(args),args.data());
        vkCmdDispatch(cmd,(f.count+63)/64,pass_count,1);
        barrier(cmd,compute|clear,write|VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT|VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT|VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy counter{0,0,counters*sizeof(unsigned)};
        vkCmdCopyBuffer(cmd,f.commands.handle(),f.stats.handle(),1,&counter);
        if (protect && history.scene_uniform) {
            // The old patch vertices only exist on the GPU. Share their mask
            // with scene, cluster and task shaders without a CPU round trip.
            const VkBufferCopy mask{mask_start*sizeof(unsigned),offsetof(VisibilityUniforms,invalid_history),
                                    sizeof(HizHistoryMask)};
            vkCmdCopyBuffer(cmd,f.commands.handle(),history.scene_uniform,1,&mask);
            barrier(cmd,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    history.scene_readers,VK_ACCESS_2_UNIFORM_READ_BIT|read);
        }
        barrier(cmd,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
        f.pending=f.ready=true;
        f.cached=!masked && !protect && (!f.hiz || history.view.params.w==0.F);
        f.cached_frustum=cull;
        f.cached_generation=f.hiz?generation:0;
        f.cached_camera=camera;
    }

    [[nodiscard]] bool recorded(unsigned index) const noexcept { return frames_[index].ready; }
    void draw(VkCommandBuffer cmd,unsigned index,unsigned pass,const SurfaceMeshFrame& mesh,bool generated) const {
        constexpr VkDeviceSize zero=0,stride=sizeof(VkDrawIndexedIndirectCommand);
        const auto& f=frames_[index];
        const VkBuffer buffer=generated?vertices_.handle():mesh.vertices.handle(),commands=f.commands.handle();
        vkCmdBindVertexBuffers(cmd,0,1,&buffer,&zero);
        vkCmdBindIndexBuffer(cmd,generated?indices_.handle():mesh.order.handle(),0,VK_INDEX_TYPE_UINT32);
        const auto offset=header*sizeof(unsigned)+pass*stride*f.count;
        if (f.compact) {
            const auto count_offset=(VkDeviceSize{counters}+pass)*sizeof(unsigned);
            vkCmdDrawIndexedIndirectCount(cmd,commands,offset,commands,count_offset,f.count,stride);
        } else {
            // Devices without drawIndirectCount get a zero-length command for
            // each rejected block. Without multiDrawIndirect, batch_ is one.
            for (unsigned start=0;start<f.count;) {
                const auto count=std::min(f.count-start,batch_);
                vkCmdDrawIndexedIndirect(cmd,commands,offset+start*stride,count,stride);
                start+=count;
            }
        }
    }
};
} // namespace nane
