/* Draw the first-milestone scene (scene.h) with one Vulkan ICD, without the
 * Vulkan loader.
 *
 * Usage: triangle ICD.so VERTEX.spv FRAGMENT.spv [IMAGE-OUT]
 *
 * The colour attachment is a linear R8G8B8A8_UNORM image in host-visible
 * memory, cleared by the render pass and stored, so the rendered pixels are
 * a plain 64 x 64 x 4 byte array that the board reads back unchanged. The
 * frame needs no transfer job: the render pass clear and the store belong to
 * the fragment job. IMAGE-OUT, when given, receives the image bytes after the
 * queue is idle; on Mesa's DRM shim no job runs and the bytes stay as
 * allocated. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_icd.h>
#include "scene.h"

static PFN_vkGetInstanceProcAddr gipa;
static VkInstance instance;
static VkDevice device;

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "triangle: %s failed: %d\n", #call, (int)r_); exit(1); } } while (0)
#define I(name) PFN_##name name = (PFN_##name)gipa(instance, #name)
#define D(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name)

static void *read_file(const char *path, size_t *bytes)
{
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END)) { fprintf(stderr, "triangle: cannot read %s\n", path); exit(1); }
    long n = ftell(f);
    rewind(f);
    void *p = malloc((size_t)n);
    if (!p || fread(p, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "triangle: short %s\n", path); exit(1); }
    fclose(f);
    *bytes = (size_t)n;
    return p;
}

static uint32_t memory_type(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags want)
{
    I(vkGetPhysicalDeviceMemoryProperties);
    VkPhysicalDeviceMemoryProperties p;
    vkGetPhysicalDeviceMemoryProperties(physical, &p);
    for (uint32_t i = 0; i < p.memoryTypeCount; ++i)
        if ((bits >> i & 1) && (p.memoryTypes[i].propertyFlags & want) == want) return i;
    fprintf(stderr, "triangle: no host-visible memory type\n");
    exit(1);
}

int main(int argc, char **argv)
{
    if (argc != 4 && argc != 5) {
        fprintf(stderr, "usage: triangle ICD.so VERTEX.spv FRAGMENT.spv [IMAGE-OUT]\n");
        return 2;
    }
    void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!icd) { fprintf(stderr, "triangle: %s\n", dlerror()); return 1; }
    PFN_vkNegotiateLoaderICDInterfaceVersion negotiate =
        (PFN_vkNegotiateLoaderICDInterfaceVersion)dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    if (!negotiate || !gipa) { fprintf(stderr, "triangle: not a Vulkan ICD\n"); return 1; }
    uint32_t version = 5;
    CHECK(negotiate(&version));

    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    CHECK(vkCreateInstance(&ici, NULL, &instance));
    I(vkEnumeratePhysicalDevices); I(vkGetDeviceProcAddr); I(vkCreateDevice);
    I(vkGetPhysicalDeviceQueueFamilyProperties);
    uint32_t count = 1;
    VkPhysicalDevice physical;
    VkResult listed = vkEnumeratePhysicalDevices(instance, &count, &physical);
    if ((listed != VK_SUCCESS && listed != VK_INCOMPLETE) || !count) {
        fprintf(stderr, "triangle: no physical device\n");
        return 1;
    }
    uint32_t families = 8;
    VkQueueFamilyProperties family[8];
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, family);
    uint32_t qf = 0;
    while (qf < families && !(family[qf].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++qf;
    if (qf == families) { fprintf(stderr, "triangle: no graphics queue\n"); return 1; }
    float priority = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    CHECK(vkCreateDevice(physical, &dci, NULL, &device));
    D(vkGetDeviceQueue); D(vkCreateImage); D(vkGetImageMemoryRequirements); D(vkAllocateMemory);
    D(vkBindImageMemory); D(vkCreateImageView); D(vkCreateRenderPass); D(vkCreateFramebuffer);
    D(vkCreateShaderModule); D(vkCreatePipelineLayout); D(vkCreateGraphicsPipelines);
    D(vkCreateBuffer); D(vkGetBufferMemoryRequirements); D(vkBindBufferMemory); D(vkMapMemory);
    D(vkCreateCommandPool); D(vkAllocateCommandBuffers); D(vkBeginCommandBuffer);
    D(vkCmdBeginRenderPass); D(vkCmdBindPipeline); D(vkCmdBindVertexBuffers); D(vkCmdDraw);
    D(vkCmdEndRenderPass); D(vkEndCommandBuffer); D(vkCreateFence); D(vkQueueSubmit);
    D(vkWaitForFences); D(vkGetImageSubresourceLayout); D(vkUnmapMemory);
    VkQueue queue;
    vkGetDeviceQueue(device, qf, 0, &queue);
    VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    /* Colour attachment. */
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {SCENE_SIZE, SCENE_SIZE, 1}, .mipLevels = 1,
        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    CHECK(vkCreateImage(device, &ii, NULL, &image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image, &req);
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = memory_type(physical, req.memoryTypeBits, host)};
    VkDeviceMemory image_memory;
    CHECK(vkAllocateMemory(device, &mai, NULL, &image_memory));
    CHECK(vkBindImageMemory(device, image, image_memory, 0));
    const VkDeviceSize image_bytes = req.size;
    VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout layout;
    vkGetImageSubresourceLayout(device, image, &sub, &layout);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    CHECK(vkCreateImageView(device, &vci, NULL, &view));

    VkAttachmentDescription attachment = {.format = ii.format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
    VkAttachmentReference colour_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &colour_ref};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
    VkRenderPass pass;
    CHECK(vkCreateRenderPass(device, &rpi, NULL, &pass));
    VkFramebufferCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
        .attachmentCount = 1, .pAttachments = &view, .width = SCENE_SIZE, .height = SCENE_SIZE, .layers = 1};
    VkFramebuffer framebuffer;
    CHECK(vkCreateFramebuffer(device, &fbi, NULL, &framebuffer));

    /* Pipeline. */
    VkShaderModule module[2];
    for (int s = 0; s < 2; ++s) {
        size_t bytes;
        uint32_t *code = read_file(argv[2 + s], &bytes);
        VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = bytes, .pCode = code};
        CHECK(vkCreateShaderModule(device, &smi, NULL, &module[s]));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = module[0], .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = module[1], .pName = "main"}};
    VkVertexInputBindingDescription binding = {0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[2] = {
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16}};
    VkPipelineVertexInputStateCreateInfo vertex_input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attributes};
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {0, 0, SCENE_SIZE, SCENE_SIZE, 0, 1};
    VkRect2D scissor = {{0, 0}, {SCENE_SIZE, SCENE_SIZE}};
    VkPipelineViewportStateCreateInfo viewport_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState blend = {.colorWriteMask = 0xf};
    VkPipelineColorBlendStateCreateInfo blend_state = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &blend};
    VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pipeline_layout;
    CHECK(vkCreatePipelineLayout(device, &pli, NULL, &pipeline_layout));
    VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex_input,
        .pInputAssemblyState = &assembly, .pViewportState = &viewport_state,
        .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pColorBlendState = &blend_state, .layout = pipeline_layout, .renderPass = pass};
    VkPipeline pipeline;
    CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &pipeline));

    /* Vertex buffer: clip position then colour, 32 bytes per vertex. */
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 96,
        .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
    VkBuffer vertices;
    CHECK(vkCreateBuffer(device, &bci, NULL, &vertices));
    vkGetBufferMemoryRequirements(device, vertices, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memory_type(physical, req.memoryTypeBits, host);
    VkDeviceMemory vertex_memory;
    CHECK(vkAllocateMemory(device, &mai, NULL, &vertex_memory));
    CHECK(vkBindBufferMemory(device, vertices, vertex_memory, 0));
    float *v;
    CHECK(vkMapMemory(device, vertex_memory, 0, VK_WHOLE_SIZE, 0, (void **)&v));
    for (unsigned i = 0; i < 3; ++i) {
        v[8 * i] = scene_clip(i, 0);
        v[8 * i + 1] = scene_clip(i, 1);
        v[8 * i + 2] = 0;
        v[8 * i + 3] = 1;
        memcpy(v + 8 * i + 4, scene_colour[i], 16);
    }
    /* Mark every image word with SCENE_MARK plus its word index. The recording
     * then identifies the image's buffer and offset from the snapshot, and a
     * replay shows which words the render pass wrote. */
    uint32_t *marked;
    CHECK(vkMapMemory(device, image_memory, 0, VK_WHOLE_SIZE, 0, (void **)&marked));
    for (uint32_t i = 0; i < image_bytes / 4; ++i) marked[i] = SCENE_MARK | i;
    vkUnmapMemory(device, image_memory);

    /* One command buffer: the render pass with one draw. */
    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers(device, &cbi, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cmd, &begin));
    VkClearValue clear;
    memcpy(clear.color.float32, scene_clear, 16);
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass,
        .framebuffer = framebuffer, .renderArea = scissor, .clearValueCount = 1, .pClearValues = &clear};
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    VkDeviceSize offset = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vertices, &offset);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
    CHECK(vkEndCommandBuffer(cmd));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(device, &fci, NULL, &fence));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));

    printf("{\"row_pitch\": %llu, \"offset\": %llu}\n", (unsigned long long)layout.rowPitch,
           (unsigned long long)layout.offset);
    if (argc == 5) {
        unsigned char *pixels;
        CHECK(vkMapMemory(device, image_memory, 0, VK_WHOLE_SIZE, 0, (void **)&pixels));
        FILE *f = fopen(argv[4], "wb");
        for (unsigned y = 0; y < SCENE_SIZE; ++y)
            if (!f || fwrite(pixels + layout.offset + y * layout.rowPitch, 1, 4 * SCENE_SIZE, f) != 4 * SCENE_SIZE)
                { fprintf(stderr, "triangle: cannot write %s\n", argv[4]); return 1; }
        fclose(f);
    }
    return 0;
}
