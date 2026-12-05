/*
 * Copyright © 2024 Vitaliy Triang3l Kuzmin
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

/* Minimal VkEvent implementation. Host-side Set/Reset/GetStatus manipulate an atomic uint32_t.
 * CmdSetEvent2 / CmdResetEvent2 record pending (event, set/reset) ops on the command buffer;
 * terakan_queue_submit() applies them in order after the cmdbuf's indirect buffers have been issued
 * to the winsys. Terakan serialises the whole submission on one queue, so no observer can see the
 * event bits between record time and the post-IB-submit apply. The CmdSetEvent2 stage mask is
 * intentionally ignored (same reason). CmdWaitEvents2 remains a no-op because serialised execution
 * on a single queue already provides the ordering it would enforce.
 */

#include "terakan_command_buffer.h"
#include "terakan_device.h"
#include "terakan_entrypoints.h"

#include "util/u_atomic.h"
#include "vk_alloc.h"
#include "vk_log.h"
#include "vk_object.h"

#include <stdint.h>
#include <vulkan/vulkan_core.h>

struct terakan_event {
   struct vk_object_base base;
   uint32_t status;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(terakan_event, base, VkEvent, VK_OBJECT_TYPE_EVENT)

VKAPI_ATTR VkResult VKAPI_CALL
terakan_CreateEvent(VkDevice const deviceHandle,
                    VkEventCreateInfo const * const pCreateInfo,
                    VkAllocationCallbacks const * const pAllocator, VkEvent * const pEvent)
{
   struct terakan_device * const device = terakan_device_from_handle(deviceHandle);

   struct terakan_event * const event =
      vk_alloc2(&device->vk.alloc, pAllocator, sizeof(struct terakan_event),
                alignof(struct terakan_event), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (event == NULL) {
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   vk_object_base_init(&device->vk, &event->base, VK_OBJECT_TYPE_EVENT);
   event->status = 0u;

   *pEvent = terakan_event_to_handle(event);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
terakan_DestroyEvent(VkDevice const deviceHandle, VkEvent const eventHandle,
                     VkAllocationCallbacks const * const pAllocator)
{
   struct terakan_event * const event = terakan_event_from_handle(eventHandle);
   if (event == NULL) {
      return;
   }
   struct terakan_device const * const device = terakan_device_from_handle(deviceHandle);
   vk_object_base_finish(&event->base);
   vk_free2(&device->vk.alloc, pAllocator, event);
}

VKAPI_ATTR VkResult VKAPI_CALL
terakan_SetEvent(UNUSED VkDevice const deviceHandle, VkEvent const eventHandle)
{
   struct terakan_event * const event = terakan_event_from_handle(eventHandle);
   p_atomic_set(&event->status, 1u);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
terakan_ResetEvent(UNUSED VkDevice const deviceHandle, VkEvent const eventHandle)
{
   struct terakan_event * const event = terakan_event_from_handle(eventHandle);
   p_atomic_set(&event->status, 0u);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
terakan_GetEventStatus(UNUSED VkDevice const deviceHandle, VkEvent const eventHandle)
{
   struct terakan_event const * const event = terakan_event_from_handle(eventHandle);
   return p_atomic_read(&event->status) ? VK_EVENT_SET : VK_EVENT_RESET;
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdSetEvent2(VkCommandBuffer const commandBuffer, VkEvent const eventHandle,
                     UNUSED VkDependencyInfo const * const pDependencyInfo)
{
   struct terakan_command_buffer * const command_buffer =
      terakan_command_buffer_from_handle(commandBuffer);
   struct terakan_event * const event = terakan_event_from_handle(eventHandle);
   (void)terakan_command_buffer_record_event_op(command_buffer, event, true);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdResetEvent2(VkCommandBuffer const commandBuffer, VkEvent const eventHandle,
                       UNUSED VkPipelineStageFlags2 const stageMask)
{
   struct terakan_command_buffer * const command_buffer =
      terakan_command_buffer_from_handle(commandBuffer);
   struct terakan_event * const event = terakan_event_from_handle(eventHandle);
   (void)terakan_command_buffer_record_event_op(command_buffer, event, false);
}

void
terakan_event_apply_status(struct terakan_event * const event, bool const set)
{
   p_atomic_set(&event->status, set ? 1u : 0u);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdWaitEvents2(UNUSED VkCommandBuffer const commandBuffer, UNUSED uint32_t const eventCount,
                       UNUSED VkEvent const * const pEvents,
                       UNUSED VkDependencyInfo const * const pDependencyInfos)
{
}
