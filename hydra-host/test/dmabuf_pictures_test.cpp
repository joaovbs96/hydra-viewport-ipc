// Pictures that OpenGL copies into dma-bufs, read by a Vulkan device of their own as another program has one: every texel
// is what the way through memory gives, whatever the OpenGL state is, and nothing is left behind.
// Exits with 77 where the pictures cannot be shared, and says why.
#define GL_GLEXT_PROTOTYPES
#include "dmabuf_pictures.h"
#include "eight_bits.h"
#include "gl_context.h"

#include <EGL/egl.h>
#include <GL/glcorearb.h>
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace {
int failed = 0;
void Check(bool ok, std::string const &what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failed;
}
void Vk(VkResult r, char const *what)
{
    if (r == VK_SUCCESS) return;
    std::printf("FAIL the reader: %s gave %d\n", what, int(r));
    std::exit(1);
}

using Pixels = std::vector<uint8_t>;  // blue, green, red, alpha

// Another program's Vulkan device: it knows a picture only by its descriptor and numbers.
class Reader {
public:
    // False without a device of that card that takes dma-bufs.
    bool Open(std::string const &node)
    {
        struct stat s{};
        void *library = dlopen("libvulkan.so.1", RTLD_NOW);
        if (!library || stat(node.c_str(), &s) != 0) return false;
        _get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo i{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        i.pApplicationInfo = &app;
        if (((PFN_vkCreateInstance)_get(nullptr, "vkCreateInstance"))(&i, nullptr, &_instance) != VK_SUCCESS) return false;
        uint32_t n = 0;
        F<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices")(_instance, &n, nullptr);
        std::vector<VkPhysicalDevice> all(n);
        F<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices")(_instance, &n, all.data());
        for (VkPhysicalDevice d : all) {
            VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm};
            F<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2")(d, &p);
            if (drm.hasRender && drm.renderMajor == int64_t(major(s.st_rdev)) && drm.renderMinor == int64_t(minor(s.st_rdev))) _physical = d;
        }
        if (!_physical) return false;
        char const *extensions[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier",
                                    "VK_EXT_queue_family_foreign", "VK_KHR_external_semaphore_fd", "VK_KHR_image_format_list"};
        const float priority = 1;
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueCount = 1; q.pQueuePriorities = &priority;
        VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        d.queueCreateInfoCount = 1; d.pQueueCreateInfos = &q; d.enabledExtensionCount = 6; d.ppEnabledExtensionNames = extensions;
        if (F<PFN_vkCreateDevice>("vkCreateDevice")(_physical, &d, nullptr, &_device) != VK_SUCCESS) return false;
        F<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(_device, 0, 0, &_queue);
        VkCommandPoolCreateInfo c{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        Vk(F<PFN_vkCreateCommandPool>("vkCreateCommandPool")(_device, &c, nullptr, &_commands), "vkCreateCommandPool");
        return true;
    }

    std::vector<DmabufFormat> Formats()
    {
        VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 p{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
        auto query = F<PFN_vkGetPhysicalDeviceFormatProperties2>("vkGetPhysicalDeviceFormatProperties2");
        query(_physical, VK_FORMAT_B8G8R8A8_UNORM, &p);
        std::vector<VkDrmFormatModifierPropertiesEXT> all(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = all.data();
        query(_physical, VK_FORMAT_B8G8R8A8_UNORM, &p);
        std::vector<DmabufFormat> formats;
        for (auto const &m : all) formats.push_back({0x34325241, m.drmFormatModifier});
        return formats;
    }

    struct Picture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint32_t w = 0, h = 0;
    };
    Picture Import(DmabufPool const &pool, size_t index)
    {
        DmabufPool::Picture const &from = pool.Pictures()[index];
        Picture p;
        p.w = pool.Width(); p.h = pool.Height();
        VkSubresourceLayout plane{};
        plane.offset = from.offset; plane.rowPitch = from.stride;
        VkImageDrmFormatModifierExplicitCreateInfoEXT layout{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
        layout.drmFormatModifier = pool.Format().modifier; layout.drmFormatModifierPlaneCount = 1; layout.pPlaneLayouts = &plane;
        VkExternalMemoryImageCreateInfo e{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &layout};
        e.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &e};
        i.imageType = VK_IMAGE_TYPE_2D; i.format = VK_FORMAT_B8G8R8A8_UNORM; i.extent = {p.w, p.h, 1};
        i.mipLevels = 1; i.arrayLayers = 1; i.samples = VK_SAMPLE_COUNT_1_BIT; i.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        i.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        Vk(F<PFN_vkCreateImage>("vkCreateImage")(_device, &i, nullptr, &p.image), "vkCreateImage");
        VkMemoryRequirements needs;
        F<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(_device, p.image, &needs);
        const int fd = dup(from.fd.Get());
        VkMemoryFdPropertiesKHR types{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        Vk(F<PFN_vkGetMemoryFdPropertiesKHR>("vkGetMemoryFdPropertiesKHR")(_device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &types), "vkGetMemoryFdPropertiesKHR");
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = p.image;
        VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &dedicated};
        import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT; import.fd = fd;
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
        a.allocationSize = VkDeviceSize(lseek(from.fd.Get(), 0, SEEK_END));
        while (!((needs.memoryTypeBits & types.memoryTypeBits) >> a.memoryTypeIndex & 1)) ++a.memoryTypeIndex;
        Vk(F<PFN_vkAllocateMemory>("vkAllocateMemory")(_device, &a, nullptr, &p.memory), "vkAllocateMemory");
        Vk(F<PFN_vkBindImageMemory>("vkBindImageMemory")(_device, p.image, p.memory, 0), "vkBindImageMemory");
        return p;
    }
    void Free(Picture &p)
    {
        F<PFN_vkDestroyImage>("vkDestroyImage")(_device, p.image, nullptr);
        F<PFN_vkFreeMemory>("vkFreeMemory")(_device, p.memory, nullptr);
        p = {};
    }

    // The picture once `fence` has signalled.
    Pixels Read(Picture const &p, UniqueFd fence)
    {
        const VkDeviceSize bytes = VkDeviceSize(p.w) * p.h * 4;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = bytes; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer buffer = VK_NULL_HANDLE;
        Vk(F<PFN_vkCreateBuffer>("vkCreateBuffer")(_device, &bi, nullptr, &buffer), "vkCreateBuffer");
        VkMemoryRequirements needs;
        F<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(_device, buffer, &needs);
        VkPhysicalDeviceMemoryProperties types;
        F<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(_physical, &types);
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        a.allocationSize = needs.size;
        constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        while (!(needs.memoryTypeBits >> a.memoryTypeIndex & 1) || (types.memoryTypes[a.memoryTypeIndex].propertyFlags & kHost) != kHost) ++a.memoryTypeIndex;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        Vk(F<PFN_vkAllocateMemory>("vkAllocateMemory")(_device, &a, nullptr, &memory), "vkAllocateMemory");
        Vk(F<PFN_vkBindBufferMemory>("vkBindBufferMemory")(_device, buffer, memory, 0), "vkBindBufferMemory");

        VkSemaphore wait = VK_NULL_HANDLE;
        if (fence) {
            VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            Vk(F<PFN_vkCreateSemaphore>("vkCreateSemaphore")(_device, &si, nullptr, &wait), "vkCreateSemaphore");
            VkImportSemaphoreFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
            import.semaphore = wait; import.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
            import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT; import.fd = fence.Release();
            Vk(F<PFN_vkImportSemaphoreFdKHR>("vkImportSemaphoreFdKHR")(_device, &import), "vkImportSemaphoreFdKHR");
        }
        VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ca.commandPool = _commands; ca.commandBufferCount = 1;
        VkCommandBuffer c = VK_NULL_HANDLE;
        Vk(F<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(_device, &ca, &c), "vkAllocateCommandBuffers");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        Vk(F<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(c, &begin), "vkBeginCommandBuffer");
        auto barrier = [&](VkImageLayout from, VkImageLayout to, uint32_t source, uint32_t target) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            b.oldLayout = from; b.newLayout = to; b.srcQueueFamilyIndex = source; b.dstQueueFamilyIndex = target;
            b.image = p.image; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            F<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        barrier(VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_FOREIGN_EXT, 0);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; region.imageExtent = {p.w, p.h, 1};
        F<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(c, p.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
        barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, 0, VK_QUEUE_FAMILY_FOREIGN_EXT);
        Vk(F<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(c), "vkEndCommandBuffer");
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        s.commandBufferCount = 1; s.pCommandBuffers = &c;
        if (wait) { s.waitSemaphoreCount = 1; s.pWaitSemaphores = &wait; s.pWaitDstStageMask = &stage; }
        Vk(F<PFN_vkQueueSubmit>("vkQueueSubmit")(_queue, 1, &s, VK_NULL_HANDLE), "vkQueueSubmit");
        Vk(F<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(_queue), "vkQueueWaitIdle");
        Pixels pixels(bytes);
        void *mapped = nullptr;
        Vk(F<PFN_vkMapMemory>("vkMapMemory")(_device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
        std::memcpy(pixels.data(), mapped, bytes);
        F<PFN_vkFreeCommandBuffers>("vkFreeCommandBuffers")(_device, _commands, 1, &c);
        if (wait) F<PFN_vkDestroySemaphore>("vkDestroySemaphore")(_device, wait, nullptr);
        F<PFN_vkDestroyBuffer>("vkDestroyBuffer")(_device, buffer, nullptr);
        F<PFN_vkFreeMemory>("vkFreeMemory")(_device, memory, nullptr);
        return pixels;
    }

private:
    template <class Function>
    Function F(char const *name) const { return (Function)_get(_instance, name); }

    PFN_vkGetInstanceProcAddr _get = nullptr;
    VkInstance _instance = VK_NULL_HANDLE;
    VkPhysicalDevice _physical = VK_NULL_HANDLE;
    VkDevice _device = VK_NULL_HANDLE;
    VkQueue _queue = VK_NULL_HANDLE;
    VkCommandPool _commands = VK_NULL_HANDLE;
};

float Half(uint16_t h)
{
    const int exponent = h >> 10 & 31, mantissa = h & 1023;
    const float size = exponent == 31 ? (mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity())
                       : exponent     ? std::ldexp(float(1024 + mantissa), exponent - 25)
                                      : std::ldexp(float(mantissa), -24);
    return h >> 15 ? -size : size;
}

// Red, green, blue and alpha as they come, to what the other program should see.
template <class Texel, class Convert>
Pixels Expected(std::vector<Texel> const &rgba, Convert const &convert)
{
    Pixels out(rgba.size());
    for (size_t i = 0; i < rgba.size(); i += 4)
        for (size_t c = 0; c < 4; ++c) out[i + (c < 3 ? 2 - c : 3)] = convert(rgba[i + c]);
    return out;
}

template <class Texel>
GLuint Texture(GLenum format, GLenum type, uint32_t w, uint32_t h, std::vector<Texel> const &rgba)
{
    GLuint t = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &t);
    glTextureStorage2D(t, 1, format, GLsizei(w), GLsizei(h));
    glTextureSubImage2D(t, 0, 0, 0, GLsizei(w), GLsizei(h), GL_RGBA, type, rgba.data());
    return t;
}

size_t OpenDescriptors()
{
    size_t n = 0;
    for ([[maybe_unused]] auto const &entry : std::filesystem::directory_iterator("/proc/self/fd")) ++n;
    return n;
}

struct Case {
    DmabufPictures &pictures;
    Reader &reader;
    void Run(std::string const &name, GLuint texture, uint32_t w, uint32_t h, Pixels const &expected)
    {
        std::string why;
        std::unique_ptr<DmabufPool> pool = pictures.MakePool(w, h, 3, &why);
        if (!pool) return Check(false, name + ": no pool: " + why);
        bool same = true;
        size_t fences = 0;
        for (uint32_t i = 0; i < 3; ++i) {
            UniqueFd fence;
            if (!pictures.Copy(texture, *pool, i, &fence, &why)) return Check(false, name + ": no copy: " + why);
            fences += bool(fence);
            Reader::Picture p = reader.Import(*pool, i);
            Pixels const seen = reader.Read(p, std::move(fence));
            size_t wrong = 0;
            for (size_t k = 0; k < seen.size(); ++k)
                if (seen[k] != expected[k] && ++wrong <= 3)
                    std::printf("     pixel %zu,%zu byte %zu: %d instead of %d\n", k / 4 % w, k / 4 / w, k % 4, seen[k], expected[k]);
            same = same && !wrong;
            reader.Free(p);
        }
        Check(same, name + (fences == 3 ? "" : " (without fences)"));
    }
};
}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::optional<HiddenGlContext> gl;
    try { gl.emplace(); } catch (GlContextError const &e) { std::printf("skipped: %s\n", e.what()); return 77; }
    gl->MakeCurrent();
    std::printf("     %s\n", gl->Describe().c_str());
    std::string const node = DmabufPictures::RenderNode();
    Reader reader;
    if (!reader.Open(node)) { std::printf("skipped: no Vulkan device for the card of OpenGL (%s)\n", node.c_str()); return 77; }
    gl->MakeCurrent();  // Vulkan can take the context away
    std::vector<DmabufFormat> const formats = reader.Formats();
    std::string why;
    std::unique_ptr<DmabufPictures> pictures = DmabufPictures::Create(node, formats, &why);
    if (!pictures) { std::printf("skipped: %s\n", why.c_str()); return 77; }

    Check(eglGetCurrentContext() != EGL_NO_CONTEXT, "the context is still there");

    auto refused = [&](std::string const &app, std::vector<DmabufFormat> const &list, char const *reason) {
        why.clear();
        const bool none = !DmabufPictures::Create(app, list, &why);
        Check(none && why.find(reason) != std::string::npos, "refused: " + why);
    };
    refused("/dev/null", formats, "another graphics card");
    refused("", formats, "does not tell");
    refused("/dev/dri/none", formats, "does not tell");
    refused(node, {}, "no layout");
    refused(node, {{0x34325241, 0x00ffffffffffffff}}, "no layout");

    Case test{*pictures, reader};
    std::vector<GLuint> textures;
    // Every half, in each channel.
    std::vector<uint16_t> halves(65536 * 4);
    for (size_t i = 0; i < 65536; ++i) for (size_t c = 0; c < 4; ++c) halves[i * 4 + c] = uint16_t(i + c * 16411);
    Pixels const halfPixels = Expected(halves, [](uint16_t h) { return EightBits(Half(h)); });
    textures.push_back(Texture(GL_RGBA16F, GL_HALF_FLOAT, 256, 256, halves));
    test.Run("every half", textures.back(), 256, 256, halfPixels);

    std::vector<float> floats;
    for (int k = 0; k < 256; ++k)
        for (float middle : {float(k) / 255, (float(k) + 0.5f) / 255})
            for (float v : {std::nextafter(middle, -1.0f), middle, std::nextafter(middle, 2.0f), middle + 0.001f}) floats.push_back(v);
    for (float v : {-1.0f, -0.0f, 1e-40f, 1e30f, std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                    std::numeric_limits<float>::quiet_NaN(), 0.5f}) floats.push_back(v);
    floats.resize(size_t(64) * 33 * 4, 0.25f);
    textures.push_back(Texture(GL_RGBA32F, GL_FLOAT, 64, 33, floats));
    test.Run("floats around every step", textures.back(), 64, 33, Expected(floats, EightBits));

    // No two pixels of a picture are the same.
    auto pattern = [](uint32_t w, uint32_t h) {
        Pixels rgba(size_t(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
                p[0] = uint8_t(x); p[1] = uint8_t(y); p[2] = uint8_t(x * 7 + y * 3); p[3] = uint8_t(x >> 8 | y >> 8 << 4);
            }
        return rgba;
    };
    auto unchanged = [](uint8_t v) { return v; };
    for (auto [w, h] : {std::pair<uint32_t, uint32_t>(1, 1), std::pair<uint32_t, uint32_t>(33, 17), std::pair<uint32_t, uint32_t>(1283, 721),
                        std::pair<uint32_t, uint32_t>(3840, 2160)}) {
        Pixels const rgba = pattern(w, h);
        const GLuint t = Texture(GL_RGBA8, GL_UNSIGNED_BYTE, w, h, rgba);
        test.Run("8 bits, " + std::to_string(w) + "x" + std::to_string(h), t, w, h, Expected(rgba, unchanged));
        glDeleteTextures(1, &t);
    }
    Pixels const small = pattern(64, 33);
    textures.push_back(Texture(GL_SRGB8_ALPHA8, GL_UNSIGNED_BYTE, 64, 33, small));
    test.Run("8 bits of sRGB stay as they are", textures.back(), 64, 33, Expected(small, unchanged));

    // A state that would spoil a copy, and that a renderer expects to find again.
    GLuint vertexArray = 0, sampler = 0;
    glGenVertexArrays(1, &vertexArray);
    glGenSamplers(1, &sampler);
    glBindVertexArray(vertexArray);
    glActiveTexture(GL_TEXTURE3);
    glBindTextureUnit(0, textures[1]);
    glBindSampler(0, sampler);
    glViewport(3, 4, 5, 6);
    glScissor(0, 0, 1, 1);
    glColorMask(GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    glBlendFunc(GL_ZERO, GL_ONE);
    glDepthFunc(GL_NEVER);
    const std::vector<GLenum> on = {GL_SCISSOR_TEST, GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_FRAMEBUFFER_SRGB, GL_RASTERIZER_DISCARD, GL_CLIP_DISTANCE1};
    for (GLenum e : on) glEnable(e);
    test.Run("every half, in a strange state", textures[0], 256, 256, halfPixels);
    test.Run("8 bits of sRGB, in a strange state", textures.back(), 64, 33, Expected(small, unchanged));
    auto number = [](GLenum name) { GLint v[4] = {}; glGetIntegerv(name, v); return v[0]; };
    GLint view[4] = {};
    GLboolean mask[4] = {};
    glGetIntegerv(GL_VIEWPORT, view);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    bool same = number(GL_ACTIVE_TEXTURE) == GL_TEXTURE3 && number(GL_VERTEX_ARRAY_BINDING) == GLint(vertexArray) &&
                number(GL_CURRENT_PROGRAM) == 0 && number(GL_POLYGON_MODE) == GL_LINE && view[0] == 3 && view[3] == 6 &&
                !mask[0] && mask[1] && !mask[2] && mask[3] && number(GL_DRAW_FRAMEBUFFER_BINDING) == 0 && number(GL_READ_FRAMEBUFFER_BINDING) == 0;
    for (GLenum e : on) { same = same && glIsEnabled(e); glDisable(e); }
    glActiveTexture(GL_TEXTURE0);
    same = same && number(GL_TEXTURE_BINDING_2D) == GLint(textures[1]) && number(GL_SAMPLER_BINDING) == GLint(sampler);
    Check(same, "the OpenGL state is as before");
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

    {
        std::unique_ptr<DmabufPool> pool = pictures->MakePool(64, 33, 2, &why);
        UniqueFd fence;
        Check(!pictures->Copy(textures[0], *pool, 0, &fence, &why) && why.find("another size") != std::string::npos, "refused: " + why);
        const GLuint odd = Texture(GL_RGB10_A2, GL_UNSIGNED_BYTE, 64, 33, small);
        Check(!pictures->Copy(odd, *pool, 0, &fence, &why) && why.find("OpenGL format") != std::string::npos, "refused: " + why);
        glDeleteTextures(1, &odd);
        // The other program still shows a picture when its pool has gone.
        Check(pictures->Copy(textures.back(), *pool, 1, &fence, &why), "a copy before the pool goes");
        Reader::Picture p = reader.Import(*pool, 1);
        pool.reset();
        Check(reader.Read(p, std::move(fence)) == Expected(small, unchanged), "a picture outlives its pool");
        reader.Free(p);
        Check(!pictures->MakePool(1u << 20, 1u << 20, 2, &why), "refused: " + why);
    }
    {
        // Pools go while OpenGL still copies into them, as at a resize, a close or the end of the sharing.
        constexpr uint32_t w = 3840, h = 2160;
        const GLuint big = Texture(GL_RGBA16F, GL_FLOAT, w, h, std::vector<float>(size_t(w) * h * 4, 0.5f));
        glFinish();
        bool copied = true;
        int running = 0;
        double most = 0;
        for (int i = 0; i < 20 && copied; ++i) {
            std::unique_ptr<DmabufPool> pool = pictures->MakePool(w, h, 3, &why);
            UniqueFd fence;
            copied = pool != nullptr;
            for (uint32_t k = 0; k < 24 && copied; ++k) copied = pictures->Copy(big, *pool, k % 3, &fence, &why);
            pollfd last{fence.Get(), POLLIN, 0};
            running += fence && poll(&last, 1, 0) == 0;
            auto const start = std::chrono::steady_clock::now();
            pool.reset();
            most = std::max(most, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
        Check(copied, "20 pools go, " + std::to_string(running) + " during a copy, in " + std::to_string(most) + " ms at most" + (copied ? "" : ": " + why));
        glDeleteTextures(1, &big);
        Check(glGetError() == GL_NO_ERROR, "no OpenGL error after them");
    }
    glFinish();
    const size_t before = OpenDescriptors();
    for (int i = 0; i < 200; ++i) {
        std::unique_ptr<DmabufPool> pool = pictures->MakePool(320 + uint32_t(i), 200, 6, &why);
        if (!pool) { Check(false, "pool " + std::to_string(i) + ": " + why); break; }
    }
    glFinish();
    const size_t after = OpenDescriptors();
    Check(after <= before + 2, "200 pools leave no descriptors: " + std::to_string(before) + " before, " + std::to_string(after) + " after");
    glDeleteTextures(GLsizei(textures.size()), textures.data());
    pictures.reset();
    Check(glGetError() == GL_NO_ERROR, "no OpenGL error at the end");
    return failed ? 1 : 0;
}
