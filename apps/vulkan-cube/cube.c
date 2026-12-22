/* SPDX-License-Identifier: MIT */
#include "cube.h"
#include <stdlib.h>
#include <string.h>

#define DEVICE_API(X) \
    X(GetDeviceQueue) X(CreateImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(BindImageMemory) \
    X(CreateImageView) X(CreateRenderPass) X(CreateFramebuffer) X(CreateShaderModule) X(CreatePipelineLayout) \
    X(CreateGraphicsPipelines) X(CreateBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) \
    X(UnmapMemory) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindVertexBuffers) X(CmdPushConstants) \
    X(CmdDraw) X(CreateFence) X(GetFenceStatus) X(QueueSubmit) X(WaitForFences) X(ResetFences) X(ResetCommandPool) \
    X(GetImageSubresourceLayout) X(DestroyFence) X(DestroyCommandPool) X(DestroyBuffer) X(FreeMemory) \
    X(DestroyPipeline) X(DestroyPipelineLayout) X(DestroyShaderModule) X(DestroyFramebuffer) X(DestroyRenderPass) \
    X(DestroyImageView) X(DestroyImage) X(CreateSemaphore) X(DestroySemaphore) X(GetSemaphoreCounterValue) X(DestroyDevice)

struct driver {
#define MEMBER(name) PFN_vk##name name;
    DEVICE_API(MEMBER)
#undef MEMBER
    VkPhysicalDeviceMemoryProperties memory;
    VkDevice d;
};
struct attachment { VkImage image; VkDeviceMemory memory; VkImageView view; };
struct target {
    struct attachment colour, depth;
    VkFramebuffer framebuffer;
    VkSubresourceLayout rows;
    void *pixels;
};
struct vertex { float position[4], colour[4]; };

static VkResult allocate(struct driver *v, const VkMemoryRequirements *req, VkMemoryPropertyFlags want,
                         VkDeviceMemory *memory)
{
    for (uint32_t i = 0; i < v->memory.memoryTypeCount; ++i) {
        if (!(req->memoryTypeBits & (1u << i)) || (v->memory.memoryTypes[i].propertyFlags & want) != want) continue;
        const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req->size, .memoryTypeIndex = i};
        return v->AllocateMemory(v->d, &info, NULL, memory);
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

static VkResult attachment(struct driver *v, int depth, struct attachment *a)
{
    const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = depth ? VK_FORMAT_D16_UNORM : VK_FORMAT_B8G8R8A8_UNORM,
        .extent = {CUBE_SIZE, CUBE_SIZE, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = depth ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR,
        .usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VkResult r = v->CreateImage(v->d, &info, NULL, &a->image);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    v->GetImageMemoryRequirements(v->d, a->image, &req);
    r = allocate(v, &req, depth ? 0 : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &a->memory);
    if (r != VK_SUCCESS) return r;
    r = v->BindImageMemory(v->d, a->image, a->memory, 0);
    if (r != VK_SUCCESS) return r;
    const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = a->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = info.format,
        .subresourceRange = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return v->CreateImageView(v->d, &view, NULL, &a->view);
}

static void vertices(struct vertex *out)
{
    /* Two triangles per face, four shared corners. Give the six faces the
     * six non-black/non-white RGB cube corners. */
    const unsigned corner[] = {0, 1, 2, 1, 3, 2};
    for (unsigned face = 0; face < 6; ++face) {
        const unsigned axis = face / 2;
        for (unsigned i = 0; i < 6; ++i, ++out) {
            out->position[axis] = (face & 1) ? 1.f : -1.f;
            out->position[(axis + 1) % 3] = (corner[i] & 1) ? 1.f : -1.f;
            out->position[(axis + 2) % 3] = (corner[i] & 2) ? 1.f : -1.f;
            for (unsigned c = 0; c < 3; ++c) out->colour[c] = (float)(((face + 1) >> c) & 1u);
            out->position[3] = out->colour[3] = 1.f;
        }
    }
}

void cube_run(PFN_vkGetInstanceProcAddr gipa, const struct cube_scene *scene, struct cube_result *out)
{
    *out = (struct cube_result){.magic = CUBE_MAGIC, .version = 3, .queues = scene->queues};
    VkInstance instance = VK_NULL_HANDLE;
    struct driver v = {0};
    struct target targets[2] = {0};
    VkRenderPass pass = VK_NULL_HANDLE;
    VkShaderModule shaders[2] = {0};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkBuffer vertex_buffer = VK_NULL_HANDLE;
    VkDeviceMemory vertex_memory = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fences[2] = {0};
    VkSemaphore timeline = VK_NULL_HANDLE;
    int pending = 0;
    PFN_vkDestroyInstance destroy_instance = NULL;
#define CHECK(call) do { VkResult status = (call); if (status != VK_SUCCESS) { \
    out->vk_result = status; out->failure_line = __LINE__; goto cleanup; } } while (0)
#define INSTANCE(name) PFN_vk##name name = (PFN_vk##name)gipa(instance, "vk" #name); \
    if (!name) { CHECK(VK_ERROR_INITIALIZATION_FAILED); }
    INSTANCE(CreateInstance);
    const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    CHECK(CreateInstance(&ici, NULL, &instance));
    INSTANCE(DestroyInstance);
    destroy_instance = DestroyInstance;
    INSTANCE(EnumeratePhysicalDevices); INSTANCE(GetPhysicalDeviceProperties); INSTANCE(GetPhysicalDeviceMemoryProperties);
    INSTANCE(GetPhysicalDeviceQueueFamilyProperties); INSTANCE(CreateDevice); INSTANCE(GetDeviceProcAddr);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    VkResult listed = EnumeratePhysicalDevices(instance, &count, &physical);
    if (listed != VK_INCOMPLETE) CHECK(listed);
    if (!count) CHECK(VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceProperties properties;
    GetPhysicalDeviceProperties(physical, &properties);
    memcpy(out->device, properties.deviceName, sizeof(out->device));
    out->driver_version = properties.driverVersion;
    GetPhysicalDeviceMemoryProperties(physical, &v.memory);
    uint32_t n = 0;
    GetPhysicalDeviceQueueFamilyProperties(physical, &n, NULL);
    VkQueueFamilyProperties *families = calloc(n, sizeof(*families));
    if (!families) CHECK(VK_ERROR_OUT_OF_HOST_MEMORY);
    GetPhysicalDeviceQueueFamilyProperties(physical, &n, families);
    uint32_t family = 0;
    while (family < n && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    uint32_t available = family < n ? families[family].queueCount : 0;
    free(families);
    if (!scene->queues || scene->queues > 2 || available < scene->queues) CHECK(VK_ERROR_FEATURE_NOT_PRESENT);
    const float priority[2] = {1, 1};
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = scene->queues, .pQueuePriorities = priority};
    const VkPhysicalDeviceTimelineSemaphoreFeatures feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .timelineSemaphore = VK_TRUE};
    const VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = scene->queues == 2 ? &feature : NULL,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    CHECK(CreateDevice(physical, &di, NULL, &v.d));
#define LOAD(name) v.name = (PFN_vk##name)GetDeviceProcAddr(v.d, "vk" #name);
    DEVICE_API(LOAD)
#undef LOAD
#define REQUIRE(name) if (!v.name) { CHECK(VK_ERROR_INITIALIZATION_FAILED); }
    DEVICE_API(REQUIRE)
#undef REQUIRE
    VkQueue queues[2];
    for (unsigned i = 0; i < scene->queues; ++i) v.GetDeviceQueue(v.d, family, i, &queues[i]);
    VkAttachmentDescription attachments[2] = {
        {.format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .finalLayout = VK_IMAGE_LAYOUT_GENERAL},
        {.format = VK_FORMAT_D16_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
    VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference zref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
        .pColorAttachments = &cref, .pDepthStencilAttachment = &zref};
    VkSubpassDependency host_read = {.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_HOST_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    VkRenderPassCreateInfo rp = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2,
        .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &sub, .dependencyCount = 1, .pDependencies = &host_read};
    CHECK(v.CreateRenderPass(v.d, &rp, NULL, &pass));
    for (unsigned i = 0; i < 2; ++i) {
        struct target *t = &targets[i];
        CHECK(attachment(&v, 0, &t->colour));
        CHECK(attachment(&v, 1, &t->depth));
        VkImageView views[] = {t->colour.view, t->depth.view};
        VkFramebufferCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
            .attachmentCount = 2, .pAttachments = views, .width = CUBE_SIZE, .height = CUBE_SIZE, .layers = 1};
        CHECK(v.CreateFramebuffer(v.d, &fb, NULL, &t->framebuffer));
        CHECK(v.MapMemory(v.d, t->colour.memory, 0, VK_WHOLE_SIZE, 0, &t->pixels));
        VkImageSubresource level = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        v.GetImageSubresourceLayout(v.d, t->colour.image, &level, &t->rows);
    }
    VkPipelineShaderStageCreateInfo stages[2];
    for (unsigned i = 0; i < 2; ++i) {
        VkShaderModuleCreateInfo sm = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = scene->shader_bytes[i], .pCode = scene->shaders[i]};
        CHECK(v.CreateShaderModule(v.d, &sm, NULL, &shaders[i]));
        stages[i] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, .module = shaders[i], .pName = "main"};
    }
    VkPushConstantRange matrix = {VK_SHADER_STAGE_VERTEX_BIT, 0, 16 * sizeof(float)};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &matrix};
    CHECK(v.CreatePipelineLayout(v.d, &pl, NULL, &layout));
    VkVertexInputBindingDescription binding = {0, sizeof(struct vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attrs[] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(struct vertex, colour)}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attrs};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {0, 0, CUBE_SIZE, CUBE_SIZE, 0, 1};
    VkRect2D rect = {{0, 0}, {CUBE_SIZE, CUBE_SIZE}};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &rect};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_LESS};
    VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo bs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &ba};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2,
        .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &bs,
        .layout = layout, .renderPass = pass};
    uint64_t start = cube_now_us();
    CHECK(v.CreateGraphicsPipelines(v.d, VK_NULL_HANDLE, 1, &pi, NULL, &pipeline));
    out->compile_us = (uint32_t)(cube_now_us() - start);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 36 * sizeof(struct vertex), .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
    CHECK(v.CreateBuffer(v.d, &bi, NULL, &vertex_buffer));
    VkMemoryRequirements req;
    v.GetBufferMemoryRequirements(v.d, vertex_buffer, &req);
    CHECK(allocate(&v, &req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &vertex_memory));
    CHECK(v.BindBufferMemory(v.d, vertex_buffer, vertex_memory, 0));
    void *mesh;
    CHECK(v.MapMemory(v.d, vertex_memory, 0, VK_WHOLE_SIZE, 0, &mesh));
    vertices(mesh);
    v.UnmapMemory(v.d, vertex_memory);
    VkCommandPoolCreateInfo cp = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    CHECK(v.CreateCommandPool(v.d, &cp, NULL, &pool));
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
    VkCommandBuffer commands[2];
    CHECK(v.AllocateCommandBuffers(v.d, &ca, commands));
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (unsigned i = 0; i < 2; ++i) CHECK(v.CreateFence(v.d, &fi, NULL, &fences[i]));
    /* Cross 2^32 when the sustained run reuses its first matrix pair. */
    const uint64_t initial = scene->rotations > 1 ? UINT32_MAX - CUBE_FRAMES / 2 : 0;
    if (scene->queues == 2) {
        const VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = initial};
        const VkSemaphoreCreateInfo create = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
        CHECK(v.CreateSemaphore(v.d, &create, NULL, &timeline));
    }
    VkClearValue clear[2] = {{.color.float32 = {0, 0, 0, 1}}, {.depthStencil = {1, 0}}};
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VkRenderPassBeginInfo rb = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass,
        .renderArea = rect, .clearValueCount = 2, .pClearValues = clear};
    VkDeviceSize offset = 0;
    _Static_assert(CUBE_FRAMES % 2 == 0, "the cube submits complete pairs");
    for (unsigned f = 0; f < scene->rotations * CUBE_FRAMES; f += 2) {
        unsigned frame = f % CUBE_FRAMES;
        if (f) {
            CHECK(v.ResetCommandPool(v.d, pool, 0));
            CHECK(v.ResetFences(v.d, 2, fences));
        }
        for (unsigned i = 0; i < 2; ++i) {
            VkCommandBuffer cmd = commands[i];
            rb.framebuffer = targets[i].framebuffer;
            CHECK(v.BeginCommandBuffer(cmd, &begin));
            v.CmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
            v.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            v.CmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, matrix.size, scene->matrix[frame + i]);
            v.CmdBindVertexBuffers(cmd, 0, 1, &vertex_buffer, &offset);
            v.CmdDraw(cmd, 36, 1, 0, 0);
            v.CmdEndRenderPass(cmd);
            CHECK(v.EndCommandBuffer(cmd));
        }
        /* The first draw waits for the second queue. A single-queue software
         * reference must omit that dependency to avoid waiting on itself. */
        const uint64_t value = initial + f / 2 + 1;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        const VkTimelineSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value};
        const VkTimelineSemaphoreSubmitInfo signal = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &value};
        VkSubmitInfo first = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &commands[0]};
        VkSubmitInfo second = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &commands[1]};
        if (timeline) {
            first.pNext = &wait;
            first.waitSemaphoreCount = 1;
            first.pWaitSemaphores = &timeline;
            first.pWaitDstStageMask = &stage;
            second.pNext = &signal;
            second.signalSemaphoreCount = 1;
            second.pSignalSemaphores = &timeline;
        }
        uint64_t submitted[2];
        /* Even a failed submit can have issued a draw before installing its fence. */
        pending = 1;
        if (scene->draw_window) scene->draw_window(f / 2, 1);
        submitted[0] = cube_now_us();
        CHECK(v.QueueSubmit(queues[0], 1, &first, fences[0]));
        if (timeline) {
            VkResult observed = v.GetFenceStatus(v.d, fences[0]);
            if (observed == VK_NOT_READY) ++out->first_pending;
            else CHECK(observed);
        }
        submitted[1] = cube_now_us();
        CHECK(v.QueueSubmit(queues[scene->queues - 1], 1, &second, fences[1]));
        for (unsigned i = 0; i < 2; ++i) {
            CHECK(v.WaitForFences(v.d, 1, &fences[i], VK_TRUE, UINT64_C(200000000)));
            struct cube_frame *record = &out->frame[frame + i];
            uint32_t us = (uint32_t)(cube_now_us() - submitted[i]);
            if (us > record->submit_us) record->submit_us = us;
        }
        if (scene->draw_window) scene->draw_window(f / 2, 0);
        pending = 0;
        if (timeline) {
            uint64_t reached;
            CHECK(v.GetSemaphoreCounterValue(v.d, timeline, &reached));
            if (reached != value) CHECK(VK_ERROR_UNKNOWN);
        }
        for (unsigned i = 0; i < 2; ++i) {
            struct target *t = &targets[i];
            cube_pixels(frame + i, &out->frame[frame + i], (const unsigned char *)t->pixels + t->rows.offset, t->rows.rowPitch);
            ++out->frames;
        }
    }
cleanup:
    /* On failure the service retains resources while a submitted job may
     * still reference them. This includes failure of the second submit. */
    if (pending) return;
    if (timeline) v.DestroySemaphore(v.d, timeline, NULL);
    for (unsigned i = 0; i < 2; ++i) if (fences[i]) v.DestroyFence(v.d, fences[i], NULL);
    if (pool) v.DestroyCommandPool(v.d, pool, NULL);
    if (vertex_buffer) v.DestroyBuffer(v.d, vertex_buffer, NULL);
    if (vertex_memory) v.FreeMemory(v.d, vertex_memory, NULL);
    if (pipeline) v.DestroyPipeline(v.d, pipeline, NULL);
    if (layout) v.DestroyPipelineLayout(v.d, layout, NULL);
    for (unsigned i = 0; i < 2; ++i) if (shaders[i]) v.DestroyShaderModule(v.d, shaders[i], NULL);
    for (unsigned i = 0; i < 2; ++i) {
        struct target *t = &targets[i];
        if (t->pixels) v.UnmapMemory(v.d, t->colour.memory);
        if (t->framebuffer) v.DestroyFramebuffer(v.d, t->framebuffer, NULL);
        struct attachment *images[] = {&t->colour, &t->depth};
        for (unsigned j = 0; j < 2; ++j) {
            if (images[j]->view) v.DestroyImageView(v.d, images[j]->view, NULL);
            if (images[j]->image) v.DestroyImage(v.d, images[j]->image, NULL);
            if (images[j]->memory) v.FreeMemory(v.d, images[j]->memory, NULL);
        }
    }
    if (pass) v.DestroyRenderPass(v.d, pass, NULL);
    if (v.d && v.DestroyDevice) v.DestroyDevice(v.d, NULL);
    if (instance && destroy_instance) destroy_instance(instance, NULL);
}
