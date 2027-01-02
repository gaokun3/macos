// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "adreno.h"
namespace gktm {
// Record a real offscreen RGBA image clear, a rectangle and a copy to the
// guarded readback BO. No imports, swapchain, or WindowServer surfaces.
struct Image {
    static constexpr unsigned width=128, height=96;
    VkImage image{};
    VkImageView view{};
    adreno::Allocation mem{};
    static void barrier(VkCommandBuffer cmd,VkImage img,VkImageLayout old,
                        VkAccessFlags src,VkAccessFlags dst) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask=src;
        b.dstAccessMask=dst;
        b.oldLayout=old;
        b.newLayout=VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        b.image=img;
        b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0,0,nullptr,0,nullptr,1,&b);
    }
    bool record(adreno::Device *d,VkCommandBuffer cmd,uint64_t dest) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType=VK_IMAGE_TYPE_2D;
        info.format=VK_FORMAT_R8G8B8A8_UNORM;
        info.extent={width,height,1};
        info.mipLevels=info.arrayLayers=1;
        info.samples=VK_SAMPLE_COUNT_1_BIT;
        info.tiling=VK_IMAGE_TILING_OPTIMAL;
        info.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if(vkCreateImage(d->handle,&info,nullptr,&image)!=VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(d->handle,image,&req);
        if(!adreno::allocate(d,req.size,req.alignment,adreno::Storage::Private,&mem) ||
           vkBindImageMemory(d->handle,image,mem.memory,mem.offset)!=VK_SUCCESS) return false;
        VkImageViewCreateInfo v{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        v.image=image;
        v.viewType=VK_IMAGE_VIEW_TYPE_2D;
        v.format=info.format;
        v.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        if (vkCreateImageView(d->handle,&v,nullptr,&view)!=VK_SUCCESS) return false;
        barrier(cmd,image,VK_IMAGE_LAYOUT_UNDEFINED,0,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView=view;
        color.imageLayout=VK_IMAGE_LAYOUT_GENERAL;
        color.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color={{1.f,0.f,0.f,1.f}};
        VkRenderingInfo render{VK_STRUCTURE_TYPE_RENDERING_INFO};
        render.layerCount=1;
        render.renderArea={{0,0},{width,height}};
        render.colorAttachmentCount=1;
        render.pColorAttachments=&color;
        vkCmdBeginRendering(cmd,&render);
        VkClearAttachment a{};
        a.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT;
        a.clearValue.color={{0.f,1.f,0.f,1.f}};
        const VkClearRect rect={{{17,19},{77,49}},0,1};
        vkCmdClearAttachments(cmd,1,&a,1,&rect);
        vkCmdEndRendering(cmd);
        barrier(cmd,image,VK_IMAGE_LAYOUT_GENERAL,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferImageCopy region={0,0,0,{VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},{0,0,0},info.extent};
        adreno::copy(cmd,image,dest,region);
        VkMemoryBarrier back{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        back.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        back.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&back,0,nullptr,0,nullptr);
        return true;
    }
    static constexpr uint32_t expected(unsigned pixel) {
        const auto x=pixel%width,y=pixel/width;
        return x>=17 && x<94 && y>=19 && y<68 ? 0xff00ff00u : 0xff0000ffu;
    }
    void release(adreno::Device *d) {
        vkDestroyImageView(d->handle,view,nullptr);
        vkDestroyImage(d->handle,image,nullptr);
        adreno::free(d,mem);
    }
};
}
