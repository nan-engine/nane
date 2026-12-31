#include "vulkan_renderer.hpp"
#include "asset_vfs.hpp"
#include "lod_transition.hpp"
#include "image_barrier.hpp"

#include <algorithm>
#include <stdexcept>

namespace nane {
#if NANE_EDITOR_ENABLED
// One CPU window, one upload arena, a single producer and a single consumer.
// No thread accesses the texture vector while the submission owner can grow it.
void VulkanRenderer::DetailQueue::start(VulkanContext& context) {
    if (worker.joinable()) return;
    buffer.resize(TextureMipSource::limit);
    upload.reserve(context,buffer.size());
    phase.store(idle,std::memory_order_relaxed);
    worker=std::jthread([this] {
        for (;;) {
            const auto current=phase.load(std::memory_order_acquire);
            if (current==stop) return;
            if (current!=reading) {
                phase.wait(current,std::memory_order_acquire);
                continue;
            }
            auto result=ready;
            try {
                mount->read_range(*source,offset,std::span(buffer).first(length));
            } catch (const std::exception&) { result=error; }
            auto pending=reading;
            if (!phase.compare_exchange_strong(pending,result,std::memory_order_release)) return;
        }
    });
}
void VulkanRenderer::DetailQueue::shutdown() noexcept {
    phase.store(stop,std::memory_order_release);
    phase.notify_one();
    if (worker.joinable()) worker.join();
    upload.stop();
    mount=nullptr;
    source=nullptr;
    index=UINT32_MAX;
    buffer.clear();
}
void VulkanRenderer::stop_detail() noexcept {
    detail_.shutdown();
    material_views_.clear();
    for (auto& texture : editor_texture_assets_) texture.consumers.clear();
    pending_detail_.clear();
}

// Reuse a descriptor only after all submissions using its previous contents.
// At most one upload is published per frame. The upload fence is ordered after
// all graphics submissions preceding that upload on the same queue.
void VulkanRenderer::bind_resident(const MaterialViews& views,VkDescriptorSet target) {
    const auto device=context_->device();
    std::array<VkCopyDescriptorSet,6> copies{};
    for (unsigned i=0;i<copies.size();++i)
        copies[i]={VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,nullptr,views.full,i,0,target,i,0,1};
    vkUpdateDescriptorSets(device,0,nullptr,static_cast<unsigned>(copies.size()),copies.data());
    std::array<VkDescriptorImageInfo,5> infos{};
    std::array<VkWriteDescriptorSet,5> writes{};
    unsigned count=0;
    for (unsigned i=0;i<views.textures.size();++i) {
        if (views.textures[i]==UINT32_MAX) continue;
        const auto& tex=editor_texture_assets_.at(views.textures[i]);
        if (!tex.tail.get() || !tex.first_mip) continue;
        const auto image=tex.first_mip==tex.initial_mip ? tex.tail.get() : tex.partial.at(tex.first_mip).get();
        infos[i]={tex.texture.sampler(),image,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        writes[count++]={.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=target,.dstBinding=i,.descriptorCount=1,
            .descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.pImageInfo=&infos[i]};
    }
    if (count) vkUpdateDescriptorSets(device,count,writes.data(),0,nullptr);
}

void VulkanRenderer::prepare_tail_binding(VkDescriptorSet& set,const std::array<unsigned,5>& textures) {
    if (!std::ranges::any_of(textures,[this](auto i){
        return i!=UINT32_MAX && editor_texture_assets_.at(i).tail.get() && editor_texture_assets_[i].first_mip;
    })) return;
    auto& views=material_views_.emplace_back();
    views.full=set;
    views.textures=textures;
    std::array<VkDescriptorSetLayout,max_frames_in_flight> layouts;
    layouts.fill(editor_material_descriptor_set_layout_);
    const VkDescriptorSetAllocateInfo allocate{.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool=material_pages_.back().pool.get(),.descriptorSetCount=profile_mips_ ? max_frames_in_flight : 1U,
        .pSetLayouts=layouts.data()};
    VK_CHECK(vkAllocateDescriptorSets(context_->device(),&allocate,views.versions.data()));
    views.tail=views.versions.front();
    bind_resident(views,views.tail);
    set=views.tail;
}

void VulkanRenderer::publish_detail() {
    bool changed_coverage = false;
    for (const auto use : editor_texture_assets_[detail_.index].consumers) {
        auto& material = material_slots_[use.slot];
        if (material.detail == UINT32_MAX) continue;
        auto& views = material_views_[material.detail];
        if (!views.tail) continue;
        views.pending_bindings |= use.bindings;
        const bool partial = std::ranges::any_of(views.textures,[this](unsigned i) {
            return i != UINT32_MAX && editor_texture_assets_[i].tail.get() && editor_texture_assets_[i].first_mip;
        });
        if (partial && !profile_mips_) continue;
        auto next = views.full;
        if (partial) {
            views.cursor = (views.cursor + 1U) % max_frames_in_flight;
            next = views.versions[views.cursor];
            bind_resident(views,next);
        }
        material.active = next;
        views.tail = partial ? next : VK_NULL_HANDLE;
        mark_batch_textures(material);
        changed_coverage |= (views.pending_bindings & material.shadow_bindings) != 0;
        views.pending_bindings = 0;
    }
    if (changed_coverage) {
        // A finer cutout or displacement can uncover a previously hidden
        // surface without any camera, transform or scene revision change.
        hiz_valid_ = false;
        static_shadow_valid_ = static_shadow_clean_live_mask_ = peer_clean_mask_ = 0;
        shadow_dirty_ = true;
        point_shadow_valid_.fill(false);
        ++caster_revision_;
    }
}

void VulkanRenderer::demand_material(const EditorModelSubmesh& part,const EditorModelDraw& draw,bool compacted) {
    const auto slot = part.material_slot;
    if (profile_mips_) return;
    if (slot >= material_slots_.size() || material_slots_[slot].detail == UINT32_MAX) return;
    auto& views = material_views_[material_slots_[slot].detail];
    if (!views.tail) return;
    // Compare projected coverage to the measured entry frame. A small camera
    // sway must not turn every visible mip tail into a request for level zero.
    const auto extent=swapchain_.extent();
    const glm::vec2 resolution{extent.width,extent.height};
    const auto& vp=previous_unjittered_view_projection_;
    const glm::vec3 direction=glm::normalize(glm::vec3(vp[0].w,vp[1].w,vp[2].w));
    float pixels{},radius{};
    for (std::size_t j=0;j<draw.instance_count;++j) {
        auto i=draw.first_instance+j;
        if (compacted) {
            if (i>=visibility_scratch_.size()) break;
            i=lod_visibility_source(visibility_scratch_[i]);
        }
        if (i>=world_bounds_.size()) continue;
        radius=std::max(radius,glm::length(world_bounds_[i].extent));
        const auto p=lod_projection(world_bounds_[i],vp,resolution);
        pixels=std::max(pixels,p.nearest_depth>0 ? p.pixels : std::max(resolution.x,resolution.y));
    }
    if (views.initial_revision==UINT32_MAX) {
        views.initial_revision=detail_revision_;
        views.initial_eye=lod_camera_position_;
        views.initial_direction=direction;
    }
    if (views.initial_revision==detail_revision_) {
        views.startup_pixels=std::max(views.startup_pixels,pixels);
        views.startup_radius=std::max(views.startup_radius,radius);
    }
    // One eighth mip of hysteresis suppresses tiny motion, while a new
    // viewing direction can expose a surface even at constant distance.
    const auto turn=glm::dot(views.initial_direction,direction);
    const auto delta=lod_camera_position_-views.initial_eye;
    const bool closer=pixels>views.startup_pixels*std::exp2(.125F);
    const bool covers_eye=pixels>=std::max(resolution.x,resolution.y);
    const auto parallax=views.startup_radius*(std::exp2(.125F)-1.F);
    const bool changed=turn<std::cos(.125F) || closer || (covers_eye && glm::dot(delta,delta)>parallax*parallax);
    for (auto index:views.textures) {
        if (index==UINT32_MAX) continue;
        auto& tex=editor_texture_assets_[index];
        if (!tex.first_mip || !tex.deferred.metadata) continue;
        if (!tex.deferred.metadata->traced_mip || changed || views.initial_revision>1)
            tex.visible_stamp=detail_revision_;
    }
}

void VulkanRenderer::pump_detail() {
    auto& q=detail_;
    if (q.upload.pending()) {
        if (!q.upload.complete()) return;
        auto& tex=editor_texture_assets_[q.index];
        if (profile_mips_) tex.last_mip_frame.at(tex.first_mip)=frame_serial_;
        tex.first_mip=q.target;
        if (!q.target && reduced_textures_) --reduced_textures_;
        if (q.target) pending_detail_.push_back(q.index);
        publish_detail();
        q.index=UINT32_MAX;
    }
    if (q.index==UINT32_MAX) {
        if (pending_detail_.empty()) return;
        // Required/visible SDK requests outrank speculative refinement.
        auto next=std::ranges::find_if(pending_detail_,[this](unsigned index) {
            const auto& request=editor_texture_assets_[index].deferred.metadata->detail;
            return request && request->load(std::memory_order_relaxed);
        });
        const bool explicit_request=next!=pending_detail_.end();
        if (!explicit_request) {
            next=std::ranges::find_if(pending_detail_,[this](unsigned index) {
                const auto& asset=editor_texture_assets_[index];
                if (profile_mips_) return asset.requested_mip<asset.first_mip &&
                    asset.visible_stamp!=UINT32_MAX && frame_serial_-asset.visible_stamp<=max_frames_in_flight;
                return asset.visible_stamp!=UINT32_MAX && asset.visible_stamp==detail_revision_;
            });
            if (next==pending_detail_.end()) return;
        }
        q.index=*next;
        pending_detail_.erase(next);
        const auto& tex=editor_texture_assets_[q.index];
        const auto& data=tex.deferred;
        q.mount=data.mount.get();
        q.source=data.source;
        // Large jumps are validated again against the newly resident view.
        // A transient change of direction should not load a full-size chain.
        q.target=profile_mips_ && !explicit_request ?
            std::max(tex.requested_mip,tex.first_mip-std::min(tex.first_mip,2U)) : 0;
        q.offset=q.source->sections.at(q.target+1).offset;
        const auto end=q.source->sections.at(tex.first_mip+1).offset;
        if (q.offset<72 || q.offset>=end || end-72>data.bytes || end-q.offset>q.buffer.size())
            throw std::runtime_error("Invalid V2 refinement request");
        q.length=end-q.offset;
        q.phase.store(DetailQueue::reading,std::memory_order_release);
        q.phase.notify_one();
        return;
    }
    const auto phase=q.phase.load(std::memory_order_acquire);
    if (phase==DetailQueue::reading) return;
    if (phase!=DetailQueue::ready) throw std::runtime_error("Failed to read texture detail from V2");
    const auto& tex=editor_texture_assets_[q.index];
    const auto& image=tex.texture;
    std::array<VkBufferImageCopy,32> regions{};
    std::size_t position=0;
    for (unsigned i=q.target;i<tex.first_mip;++i) {
        const auto& s=q.source->sections.at(i+1);
        const auto width=std::max(1U,image.width()>>i);
        const auto height=std::max(1U,image.height()>>i);
        const auto bytes=image.format()==VK_FORMAT_BC4_UNORM_BLOCK ? 8ULL : 16ULL;
        const auto required=bytes*((width+3)/4)*((height+3)/4);
        if (s.kind!="mip" || s.number!=i || s.offset!=q.offset+position || s.size>q.length-position ||
            s.size!=required || position%bytes)
            throw std::runtime_error("Inconsistent V2 mip coverage");
        regions[i-q.target]={.bufferOffset=position,.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,i,0,1},
            .imageExtent={width,height,1}};
        position+=s.size;
    }
    if (position!=q.length) throw std::runtime_error("Incomplete V2 mip coverage");
    q.upload.begin(*context_,q.length);
    (void)q.upload.stage(std::as_bytes(std::span(q.buffer).first(q.length)));
    const auto cmd=q.upload.command_buffer();
    transition_image(cmd,image.image(),VK_IMAGE_ASPECT_COLOR_BIT,VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_PIPELINE_STAGE_2_NONE,VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,q.target,tex.first_mip-q.target);
    vkCmdCopyBufferToImage(cmd,q.upload.buffer(),image.image(),VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        tex.first_mip-q.target,regions.data());
    transition_image(cmd,image.image(),VK_IMAGE_ASPECT_COLOR_BIT,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,VK_PIPELINE_STAGE_2_TRANSFER_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,q.target,tex.first_mip-q.target);
    q.upload.submit();
}
#endif
} // namespace nane
