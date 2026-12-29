#include "dmabuf_pictures.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>

UniqueFd::~UniqueFd() { if (_fd >= 0) close(_fd); }

namespace {
constexpr uint32_t kArgb8888 = 0x34325241;  // DRM_FORMAT_ARGB8888: blue, green, red, alpha in memory
constexpr VkFormat kVulkanFormat = VK_FORMAT_B8G8R8A8_UNORM;
constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
constexpr uint64_t kWaitNs = 2'000'000'000;
constexpr std::chrono::milliseconds kFenceWait{250};

bool HasWord(char const *list, char const *name)
{
    const size_t n = std::strlen(name);
    for (char const *p = list ? std::strstr(list, name) : nullptr; p; p = std::strstr(p + n, name))
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0')) return true;
    return false;
}

std::string Hex(unsigned long long v)
{
    char text[24];
    std::snprintf(text, sizeof text, "0x%llx", v);
    return text;
}

// Waits for a sync_file, within kFenceWait.
bool Signals(int fence)
{
    using Clock = std::chrono::steady_clock;
    auto const end = Clock::now() + kFenceWait;
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
        pollfd p{fence, POLLIN, 0};
        const int n = poll(&p, 1, int(std::max<long long>(left, 0)));
        if (n > 0) return (p.revents & POLLIN) != 0;
        if (n == 0 || (errno != EINTR && errno != EAGAIN)) return false;
    }
}

bool Fail(std::string *why, std::string reason)
{
    if (why) *why = std::move(reason);
    return false;
}

using ImageTarget = void (*)(GLenum target, void *image);
using ImageTargetStorage = void (*)(GLenum target, void *image, GLint const *attributes);

#define GL_FUNCTIONS(X) \
    X(PFNGLACTIVETEXTUREPROC, ActiveTexture) X(PFNGLATTACHSHADERPROC, AttachShader) X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer) \
    X(PFNGLBINDSAMPLERPROC, BindSampler) X(PFNGLBINDTEXTUREPROC, BindTexture) X(PFNGLBINDVERTEXARRAYPROC, BindVertexArray) \
    X(PFNGLBLITFRAMEBUFFERPROC, BlitFramebuffer) X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus) \
    X(PFNGLCOLORMASKIPROC, ColorMaski) X(PFNGLCOMPILESHADERPROC, CompileShader) X(PFNGLCREATEPROGRAMPROC, CreateProgram) \
    X(PFNGLCREATESHADERPROC, CreateShader) X(PFNGLDELETEFRAMEBUFFERSPROC, DeleteFramebuffers) \
    X(PFNGLDELETEPROGRAMPROC, DeleteProgram) X(PFNGLDELETESHADERPROC, DeleteShader) X(PFNGLDELETETEXTURESPROC, DeleteTextures) \
    X(PFNGLDELETEVERTEXARRAYSPROC, DeleteVertexArrays) X(PFNGLDISABLEPROC, Disable) X(PFNGLDRAWARRAYSPROC, DrawArrays) \
    X(PFNGLENABLEPROC, Enable) X(PFNGLFINISHPROC, Finish) X(PFNGLFLUSHPROC, Flush) \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D) X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) \
    X(PFNGLGENTEXTURESPROC, GenTextures) X(PFNGLGENVERTEXARRAYSPROC, GenVertexArrays) X(PFNGLGETBOOLEANI_VPROC, GetBooleani_v) \
    X(PFNGLGETERRORPROC, GetError) X(PFNGLGETINTEGERVPROC, GetIntegerv) X(PFNGLGETPROGRAMIVPROC, GetProgramiv) X(PFNGLGETPROGRAMINFOLOGPROC, GetProgramInfoLog) \
    X(PFNGLGETTEXTURELEVELPARAMETERIVPROC, GetTextureLevelParameteriv) X(PFNGLISENABLEDPROC, IsEnabled) \
    X(PFNGLLINKPROGRAMPROC, LinkProgram) X(PFNGLPOLYGONMODEPROC, PolygonMode) X(PFNGLSHADERSOURCEPROC, ShaderSource) \
    X(PFNGLUSEPROGRAMPROC, UseProgram) X(PFNGLVIEWPORTPROC, Viewport)

#define VULKAN_FUNCTIONS(X) \
    X(AllocateCommandBuffers) X(AllocateMemory) X(BeginCommandBuffer) X(BindImageMemory) X(CmdPipelineBarrier) \
    X(CreateCommandPool) X(CreateFence) X(CreateImage) X(DestroyCommandPool) X(DestroyDevice) X(DestroyFence) \
    X(DestroyImage) X(DeviceWaitIdle) X(EndCommandBuffer) X(FreeCommandBuffers) X(FreeMemory) X(GetDeviceQueue) \
    X(GetImageDrmFormatModifierPropertiesEXT) X(GetImageMemoryRequirements) X(GetImageSubresourceLayout) \
    X(GetMemoryFdKHR) X(QueueSubmit) X(WaitForFences)

#define INSTANCE_FUNCTIONS(X) \
    X(CreateDevice) X(DestroyInstance) X(EnumerateDeviceExtensionProperties) X(EnumeratePhysicalDevices) \
    X(GetDeviceProcAddr) X(GetPhysicalDeviceFormatProperties2) X(GetPhysicalDeviceImageFormatProperties2) \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceQueueFamilyProperties)

constexpr std::array kDeviceExtensions = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
};
// What Vulkan 1.1 does not have in its core, but the modifiers need.
constexpr std::array kOlderExtensions = {VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME};

struct Gl {
#define X(type, name) type name = nullptr;
    GL_FUNCTIONS(X)
#undef X
    ImageTarget imageTarget = nullptr;
    ImageTargetStorage imageTargetStorage = nullptr;

    bool Load(std::string *why)
    {
        char const *missing = nullptr;
#define X(type, name) if (!(name = (type)eglGetProcAddress("gl" #name))) missing = "gl" #name;
        GL_FUNCTIONS(X)
#undef X
        if (missing) return Fail(why, std::string("OpenGL has no ") + missing);
        // EGL gives an address for every name: only the lists tell what there is.
        auto getString = (PFNGLGETSTRINGIPROC)eglGetProcAddress("glGetStringi");
        GLint count = 0;
        GetIntegerv(GL_NUM_EXTENSIONS, &count);
        bool storage = false, target = false;
        for (GLint i = 0; getString && i < count; ++i) {
            auto const *name = (char const *)getString(GL_EXTENSIONS, GLuint(i));
            storage |= name && !std::strcmp(name, "GL_EXT_EGL_image_storage");
            target |= name && !std::strcmp(name, "GL_OES_EGL_image");
        }
        if (storage) imageTargetStorage = (ImageTargetStorage)eglGetProcAddress("glEGLImageTargetTexStorageEXT");
        if (target) imageTarget = (ImageTarget)eglGetProcAddress("glEGLImageTargetTexture2DOES");
        if (!imageTargetStorage && !imageTarget) return Fail(why, "OpenGL cannot use pictures of EGL");
        return true;
    }
    // True when an error was there.
    bool TakeError()
    {
        bool any = false;
        for (int i = 0; i < 16 && GetError() != GL_NO_ERROR; ++i) any = true;
        return any;
    }
};

// NVIDIA's Vulkan driver calls eglReleaseThread while an instance is made, also when OpenGL is another driver's: the
// thread then has no context. This gives it back.
class KeepsContext {
public:
    ~KeepsContext()
    {
        eglBindAPI(_api);
        if (eglGetCurrentContext() != _context) eglMakeCurrent(_display, _draw, _read, _context);
    }

private:
    EGLenum _api = eglQueryAPI();
    EGLDisplay _display = eglGetCurrentDisplay();
    EGLContext _context = eglGetCurrentContext();
    EGLSurface _draw = eglGetCurrentSurface(EGL_DRAW), _read = eglGetCurrentSurface(EGL_READ);
};

struct Egl {
    EGLDisplay display = EGL_NO_DISPLAY;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC modifiers = nullptr;
    PFNEGLCREATESYNCKHRPROC createSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC fenceFd = nullptr;

    bool Load(std::string *why)
    {
        display = eglGetCurrentDisplay();
        if (display == EGL_NO_DISPLAY) return Fail(why, "no EGL context");
        char const *extensions = eglQueryString(display, EGL_EXTENSIONS);
        for (char const *name : {"EGL_KHR_image_base", "EGL_EXT_image_dma_buf_import", "EGL_EXT_image_dma_buf_import_modifiers"})
            if (!HasWord(extensions, name)) return Fail(why, std::string("the OpenGL driver has no ") + name);
        createImage = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
        destroyImage = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
        modifiers = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
        if (!createImage || !destroyImage || !modifiers) return Fail(why, "EGL has no functions for dma-bufs");
        if (HasWord(extensions, "EGL_ANDROID_native_fence_sync")) {  // else each copy waits for the card
            createSync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
            destroySync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
            fenceFd = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
        }
        return true;
    }
    // The layouts of ARGB8888 that OpenGL can draw into.
    std::vector<uint64_t> Drawable() const
    {
        EGLint count = 0;
        if (!modifiers(display, EGLint(kArgb8888), 0, nullptr, nullptr, &count) || count < 1) return {};
        std::vector<EGLuint64KHR> all(size_t(count), 0);
        std::vector<EGLBoolean> externalOnly(size_t(count), EGL_FALSE);
        if (!modifiers(display, EGLint(kArgb8888), count, all.data(), externalOnly.data(), &count)) return {};
        std::vector<uint64_t> drawable;
        for (EGLint i = 0; i < count; ++i) if (!externalOnly[size_t(i)]) drawable.push_back(all[size_t(i)]);
        return drawable;
    }
};

struct DeviceNumber {
    int64_t major = -1, minor = -1;
    bool operator==(DeviceNumber const &o) const { return major == o.major && minor == o.minor; }
};
bool NumberOf(std::string const &file, DeviceNumber *number)
{
    struct stat s{};
    if (file.empty() || stat(file.c_str(), &s) != 0 || !S_ISCHR(s.st_mode)) return false;
    *number = {int64_t(major(s.st_rdev)), int64_t(minor(s.st_rdev))};
    return true;
}
}  // namespace

struct DmabufPictures::Impl {
    Gl gl;
    Egl egl;
    void *library = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool commands = VK_NULL_HANDLE;
    std::vector<uint64_t> modifiers;  // of ARGB8888, for both sides
    uint32_t mostWidth = UINT32_MAX, mostHeight = UINT32_MAX;  // of a picture in any of them
    GLuint program = 0, vertexArray = 0, readFramebuffer = 0;
#define X(name) PFN_vk##name name = nullptr;
    INSTANCE_FUNCTIONS(X)
    VULKAN_FUNCTIONS(X)
#undef X

    ~Impl()
    {
        KeepsContext keep;
        if (program) gl.DeleteProgram(program);
        if (vertexArray) gl.DeleteVertexArrays(1, &vertexArray);
        if (readFramebuffer) gl.DeleteFramebuffers(1, &readFramebuffer);
        if (device) {
            if (DeviceWaitIdle) DeviceWaitIdle(device);
            if (commands) DestroyCommandPool(device, commands, nullptr);
            if (DestroyDevice) DestroyDevice(device, nullptr);
        }
        if (instance && DestroyInstance) DestroyInstance(instance, nullptr);
        if (library) dlclose(library);
    }

    bool OpenVulkan(DeviceNumber const &card, std::string *why)
    {
        KeepsContext keep;
        library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library) return Fail(why, "no Vulkan on this system");
        auto get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
        auto create = get ? (PFN_vkCreateInstance)get(nullptr, "vkCreateInstance") : nullptr;
        // Missing in Vulkan 1.0.
        if (!create || !get(nullptr, "vkEnumerateInstanceVersion")) return Fail(why, "Vulkan is older than 1.1");
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;
        if (create(&info, nullptr, &instance) != VK_SUCCESS) { instance = VK_NULL_HANDLE; return Fail(why, "Vulkan does not start"); }
#define X(name) if (!(name = (PFN_vk##name)get(instance, "vk" #name))) return Fail(why, "Vulkan has no vk" #name);
        INSTANCE_FUNCTIONS(X)
#undef X
        if (!FindCard(card)) return Fail(why, "Vulkan does not have the graphics card of OpenGL");
        return OpenDevice(why);
    }

    std::vector<VkExtensionProperties> Extensions(VkPhysicalDevice of) const
    {
        uint32_t n = 0;
        if (EnumerateDeviceExtensionProperties(of, nullptr, &n, nullptr) != VK_SUCCESS) return {};
        std::vector<VkExtensionProperties> all(n);
        if (EnumerateDeviceExtensionProperties(of, nullptr, &n, all.data()) < VK_SUCCESS) return {};
        all.resize(n);
        return all;
    }
    static bool Has(std::vector<VkExtensionProperties> const &all, char const *name)
    {
        return std::any_of(all.begin(), all.end(), [&](auto const &e) { return !std::strcmp(e.extensionName, name); });
    }

    bool FindCard(DeviceNumber const &card)
    {
        uint32_t n = 0;
        if (EnumeratePhysicalDevices(instance, &n, nullptr) != VK_SUCCESS) return false;
        std::vector<VkPhysicalDevice> all(n);
        if (EnumeratePhysicalDevices(instance, &n, all.data()) < VK_SUCCESS) return false;
        all.resize(n);
        for (VkPhysicalDevice d : all) {
            VkPhysicalDeviceProperties plain;
            GetPhysicalDeviceProperties(d, &plain);
            if (plain.apiVersion < VK_API_VERSION_1_1 || !Has(Extensions(d), VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) continue;
            VkPhysicalDeviceDrmPropertiesEXT drm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drm};
            GetPhysicalDeviceProperties2(d, &properties);
            if (drm.hasRender && DeviceNumber{drm.renderMajor, drm.renderMinor} == card) { physical = d; return true; }
        }
        return false;
    }

    bool OpenDevice(std::string *why)
    {
        auto const present = Extensions(physical);
        std::vector<char const *> wanted(kDeviceExtensions.begin(), kDeviceExtensions.end());
        for (char const *name : wanted)
            if (!Has(present, name)) return Fail(why, std::string("the Vulkan driver has no ") + name);
        for (char const *name : kOlderExtensions) if (Has(present, name)) wanted.push_back(name);

        // Any family can change the owner of a picture.
        uint32_t n = 0;
        GetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
        std::vector<VkQueueFamilyProperties> families(n);
        GetPhysicalDeviceQueueFamilyProperties(physical, &n, families.data());
        constexpr VkQueueFlags kAny = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        family = 0;
        while (family < n && !(families[family].queueCount && (families[family].queueFlags & kAny))) ++family;
        if (family == n) return Fail(why, "the Vulkan device has no queue");

        const float priority = 0;
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueFamilyIndex = family; q.queueCount = 1; q.pQueuePriorities = &priority;
        VkDeviceCreateInfo d{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        d.queueCreateInfoCount = 1; d.pQueueCreateInfos = &q;
        d.enabledExtensionCount = uint32_t(wanted.size()); d.ppEnabledExtensionNames = wanted.data();
        if (CreateDevice(physical, &d, nullptr, &device) != VK_SUCCESS) { device = VK_NULL_HANDLE; return Fail(why, "no Vulkan device"); }
#define X(name) if (!(name = (PFN_vk##name)GetDeviceProcAddr(device, "vk" #name))) return Fail(why, "the Vulkan driver has no vk" #name);
        VULKAN_FUNCTIONS(X)
#undef X
        GetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo c{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        c.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT; c.queueFamilyIndex = family;
        if (CreateCommandPool(device, &c, nullptr, &commands) != VK_SUCCESS) { commands = VK_NULL_HANDLE; return Fail(why, "no Vulkan command pool"); }
        return true;
    }

    // Whether Vulkan can make pictures of this layout, in one plane, for other programs. Notes their largest size.
    bool Exports(uint64_t modifier)
    {
        VkDrmFormatModifierPropertiesListEXT list{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
        VkFormatProperties2 format{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
        GetPhysicalDeviceFormatProperties2(physical, kVulkanFormat, &format);
        std::vector<VkDrmFormatModifierPropertiesEXT> all(list.drmFormatModifierCount);
        list.pDrmFormatModifierProperties = all.data();
        GetPhysicalDeviceFormatProperties2(physical, kVulkanFormat, &format);
        const bool onePlane = std::any_of(all.begin(), all.end(), [&](auto const &m) {
            return m.drmFormatModifier == modifier && m.drmFormatModifierPlaneCount == 1;
        });
        if (!onePlane) return false;
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT m{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
        m.drmFormatModifier = modifier;
        VkPhysicalDeviceExternalImageFormatInfo e{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &m};
        e.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkPhysicalDeviceImageFormatInfo2 i{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &e};
        i.format = kVulkanFormat; i.type = VK_IMAGE_TYPE_2D; i.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT; i.usage = kUsage;
        VkExternalImageFormatProperties external{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &external};
        if (GetPhysicalDeviceImageFormatProperties2(physical, &i, &properties) != VK_SUCCESS ||
            !(external.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) return false;
        mostWidth = std::min(mostWidth, properties.imageFormatProperties.maxExtent.width);
        mostHeight = std::min(mostHeight, properties.imageFormatProperties.maxExtent.height);
        return true;
    }

    bool MakeProgram(std::string *why)
    {
        // Half and float texels as EightBits has them; the division gives back the same number in 8 bits.
        char const *vertex = "#version 450\n"
                             "void main() { gl_Position = vec4(vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4.0 - 1.0, 0.0, 1.0); }";
        char const *fragment = R"(#version 450
layout(binding = 0) uniform sampler2D picture;
layout(location = 0) out vec4 color;
void main()
{
    vec4 v = texelFetch(picture, ivec2(gl_FragCoord.xy), 0);
    precise vec4 n = floor(v * 255.0 + 0.5);
    n = mix(n, vec4(255.0), greaterThanEqual(v, vec4(1.0)));
    n = mix(vec4(0.0), n, greaterThan(v, vec4(0.0)));
    n = mix(n, vec4(0.0), isnan(v));
    color = n / 255.0;
}
)";
        program = gl.CreateProgram();
        for (auto [kind, text] : {std::pair<GLenum, char const *>(GL_VERTEX_SHADER, vertex), std::pair<GLenum, char const *>(GL_FRAGMENT_SHADER, fragment)}) {
            const GLuint shader = gl.CreateShader(kind);
            gl.ShaderSource(shader, 1, &text, nullptr);
            gl.CompileShader(shader);
            gl.AttachShader(program, shader);
            gl.DeleteShader(shader);  // goes with the program
        }
        gl.LinkProgram(program);
        GLint linked = GL_FALSE;
        gl.GetProgramiv(program, GL_LINK_STATUS, &linked);
        gl.GenVertexArrays(1, &vertexArray);
        gl.GenFramebuffers(1, &readFramebuffer);
        if (linked) return true;
        char log[512] = "";
        gl.GetProgramInfoLog(program, sizeof log, nullptr, log);
        return Fail(why, std::string("the shader for the copy does not link: ") + log);
    }

    // Gives a new picture to OpenGL and the other process: Vulkan itself never uses it again.
    bool HandOver(VkImage image)
    {
        VkCommandBufferAllocateInfo a{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        a.commandPool = commands; a.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; a.commandBufferCount = 1;
        VkCommandBuffer c = VK_NULL_HANDLE;
        if (AllocateCommandBuffers(device, &a, &c) != VK_SUCCESS) return false;
        const bool ok = HandOver(image, c);
        FreeCommandBuffers(device, commands, 1, &c);
        return ok;
    }
    bool HandOver(VkImage image, VkCommandBuffer c)
    {
        VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (BeginCommandBuffer(c, &b) != VK_SUCCESS) return false;
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = family; barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        barrier.image = image; barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        if (EndCommandBuffer(c) != VK_SUCCESS) return false;
        VkFenceCreateInfo f{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence done = VK_NULL_HANDLE;
        if (CreateFence(device, &f, nullptr, &done) != VK_SUCCESS) return false;
        VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        s.commandBufferCount = 1; s.pCommandBuffers = &c;
        const bool ok = QueueSubmit(queue, 1, &s, done) == VK_SUCCESS && WaitForFences(device, 1, &done, VK_TRUE, kWaitNs) == VK_SUCCESS;
        if (!ok) DeviceWaitIdle(device);
        DestroyFence(device, done, nullptr);
        return ok;
    }

    UniqueFd Fence()
    {
        if (egl.createSync && egl.destroySync && egl.fenceFd) {
            if (EGLSyncKHR sync = egl.createSync(egl.display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr); sync != EGL_NO_SYNC_KHR) {
                gl.Flush();  // the fence has no descriptor before
                UniqueFd fd(egl.fenceFd(egl.display, sync));
                egl.destroySync(egl.display, sync);
                if (fd) return fd;
            }
        }
        gl.Finish();
        return {};
    }
};

struct DmabufPool::Impl {
    std::shared_ptr<DmabufPictures::Impl> owner;
    uint32_t width = 0, height = 0;
    DmabufFormat format;
    std::vector<Picture> pictures;
    struct Memory {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        GLuint texture = 0, framebuffer = 0;
    };
    std::vector<Memory> memory;
    bool copied = false;   // OpenGL has work with the pictures
    UniqueFd last;         // the fence of the last copy
    bool checked = false;  // the first copy had no OpenGL error

    ~Impl()
    {
        if (!owner) return;
        if (copied) owner->gl.Finish();  // no copy may still write into the memory when it goes
        // A driver can signal the fence a little after glFinish, which has waited for the copies already.
        if (last && !Signals(last.Get()))
            std::fprintf(stderr, "[hvh] the fence of a shared picture stays open after glFinish\n");
        for (Memory &m : memory) {
            if (m.framebuffer) owner->gl.DeleteFramebuffers(1, &m.framebuffer);
            if (m.texture) owner->gl.DeleteTextures(1, &m.texture);
            if (m.image) owner->DestroyImage(owner->device, m.image, nullptr);
            if (m.memory) owner->FreeMemory(owner->device, m.memory, nullptr);
        }
    }

    bool AddPicture(std::string *why)
    {
        DmabufPictures::Impl &v = *owner;
        Memory &m = memory.emplace_back();
        // All pictures of a pool have the layout of the first.
        std::vector<uint64_t> const layouts = pictures.empty() ? v.modifiers : std::vector<uint64_t>{format.modifier};
        VkImageDrmFormatModifierListCreateInfoEXT list{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        list.drmFormatModifierCount = uint32_t(layouts.size()); list.pDrmFormatModifiers = layouts.data();
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &list};
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo i{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &external};
        i.imageType = VK_IMAGE_TYPE_2D; i.format = kVulkanFormat; i.extent = {width, height, 1};
        i.mipLevels = 1; i.arrayLayers = 1; i.samples = VK_SAMPLE_COUNT_1_BIT;
        i.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT; i.usage = kUsage;
        if (v.CreateImage(v.device, &i, nullptr, &m.image) != VK_SUCCESS) { m.image = VK_NULL_HANDLE; return Fail(why, "Vulkan does not make the picture"); }

        VkMemoryRequirements needs;
        v.GetImageMemoryRequirements(v.device, m.image, &needs);
        VkPhysicalDeviceMemoryProperties types;
        v.GetPhysicalDeviceMemoryProperties(v.physical, &types);
        uint32_t type = 0;
        while (type < types.memoryTypeCount && !((needs.memoryTypeBits >> type & 1) &&
               (types.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) ++type;
        if (type == types.memoryTypeCount) return Fail(why, "no memory on the graphics card for the picture");
        if (needs.size > types.memoryHeaps[types.memoryTypes[type].heapIndex].size) return Fail(why, "the graphics card has no memory for the picture");
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = m.image;
        VkExportMemoryAllocateInfo exported{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &dedicated};
        exported.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exported};
        a.allocationSize = needs.size; a.memoryTypeIndex = type;
        if (v.AllocateMemory(v.device, &a, nullptr, &m.memory) != VK_SUCCESS) { m.memory = VK_NULL_HANDLE; return Fail(why, "the graphics card has no memory for the picture"); }
        if (v.BindImageMemory(v.device, m.image, m.memory, 0) != VK_SUCCESS || !v.HandOver(m.image)) return Fail(why, "Vulkan does not hand the picture over");

        VkImageDrmFormatModifierPropertiesEXT chosen{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        if (v.GetImageDrmFormatModifierPropertiesEXT(v.device, m.image, &chosen) != VK_SUCCESS) return Fail(why, "Vulkan does not tell the picture's layout");
        const VkImageSubresource plane{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout layout{};
        v.GetImageSubresourceLayout(v.device, m.image, &plane, &layout);
        VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        get.memory = m.memory; get.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int fd = -1;
        if (v.GetMemoryFdKHR(v.device, &get, &fd) != VK_SUCCESS || fd < 0) return Fail(why, "Vulkan does not export the picture");
        format = {kArgb8888, chosen.drmFormatModifier};
        Picture &p = pictures.emplace_back();
        p.fd = UniqueFd(fd); p.offset = uint32_t(layout.offset); p.stride = uint32_t(layout.rowPitch);
        return Attach(p, m, why);
    }

    // The picture as a texture that OpenGL draws into.
    bool Attach(Picture const &p, Memory &m, std::string *why)
    {
        Gl &gl = owner->gl;
        const EGLint attributes[] = {
            EGL_WIDTH, EGLint(width), EGL_HEIGHT, EGLint(height), EGL_LINUX_DRM_FOURCC_EXT, EGLint(format.fourcc),
            EGL_DMA_BUF_PLANE0_FD_EXT, p.fd.Get(), EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGLint(p.offset),
            EGL_DMA_BUF_PLANE0_PITCH_EXT, EGLint(p.stride),
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGLint(uint32_t(format.modifier)),
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGLint(uint32_t(format.modifier >> 32)), EGL_NONE};
        EGLImageKHR image = owner->egl.createImage(owner->egl.display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes);
        if (image == EGL_NO_IMAGE_KHR) return Fail(why, "OpenGL does not take a picture of layout " + Hex(format.modifier));
        GLint texture = 0, draw = 0, read = 0;
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
        gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        gl.TakeError();
        gl.GenTextures(1, &m.texture);
        gl.BindTexture(GL_TEXTURE_2D, m.texture);
        if (gl.imageTargetStorage) gl.imageTargetStorage(GL_TEXTURE_2D, image, nullptr);
        else gl.imageTarget(GL_TEXTURE_2D, image);
        gl.GenFramebuffers(1, &m.framebuffer);
        gl.BindFramebuffer(GL_FRAMEBUFFER, m.framebuffer);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m.texture, 0);
        const bool ok = gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && !gl.TakeError();
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(draw));
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(read));
        gl.BindTexture(GL_TEXTURE_2D, GLuint(texture));
        owner->egl.destroyImage(owner->egl.display, image);  // the texture keeps the memory
        return ok ? true : Fail(why, "OpenGL cannot draw into a picture of layout " + Hex(format.modifier));
    }
};

namespace {
// The state that a copy changes, and as it was again at the end.
class SavedState {
public:
    explicit SavedState(Gl &gl) : _gl(gl)
    {
        gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &_draw);
        gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &_read);
        gl.GetIntegerv(GL_VIEWPORT, _viewport);
        gl.GetIntegerv(GL_CURRENT_PROGRAM, &_program);
        gl.GetIntegerv(GL_VERTEX_ARRAY_BINDING, &_vertexArray);
        gl.GetIntegerv(GL_POLYGON_MODE, _polygonMode);
        gl.GetIntegerv(GL_ACTIVE_TEXTURE, &_unit);
        gl.ActiveTexture(GL_TEXTURE0);
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &_texture);
        gl.GetIntegerv(GL_SAMPLER_BINDING, &_sampler);
        gl.GetBooleani_v(GL_COLOR_WRITEMASK, 0, _mask);
        for (size_t i = 0; i < kSwitches.size(); ++i) {
            _on[i] = gl.IsEnabled(kSwitches[i]);
            if (_on[i]) gl.Disable(kSwitches[i]);
        }
        gl.ColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    ~SavedState()
    {
        _gl.ColorMaski(0, _mask[0], _mask[1], _mask[2], _mask[3]);
        for (size_t i = 0; i < kSwitches.size(); ++i) if (_on[i]) _gl.Enable(kSwitches[i]);
        _gl.BindTexture(GL_TEXTURE_2D, GLuint(_texture));
        _gl.BindSampler(0, GLuint(_sampler));
        _gl.ActiveTexture(GLenum(_unit));
        _gl.PolygonMode(GL_FRONT_AND_BACK, GLenum(_polygonMode[0]));
        _gl.BindVertexArray(GLuint(_vertexArray));
        _gl.UseProgram(GLuint(_program));
        _gl.Viewport(_viewport[0], _viewport[1], _viewport[2], _viewport[3]);
        _gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(_draw));
        _gl.BindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(_read));
    }
    SavedState(SavedState const &) = delete;
    SavedState &operator=(SavedState const &) = delete;

private:
    static constexpr std::array<GLenum, 17> kSwitches = {
        GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_DITHER, GL_FRAMEBUFFER_SRGB,
        GL_RASTERIZER_DISCARD, GL_COLOR_LOGIC_OP,
        GL_CLIP_DISTANCE0, GL_CLIP_DISTANCE1, GL_CLIP_DISTANCE2, GL_CLIP_DISTANCE3,
        GL_CLIP_DISTANCE4, GL_CLIP_DISTANCE5, GL_CLIP_DISTANCE6, GL_CLIP_DISTANCE7};
    Gl &_gl;
    GLint _draw = 0, _read = 0, _viewport[4] = {}, _program = 0, _vertexArray = 0, _polygonMode[2] = {}, _unit = 0, _texture = 0, _sampler = 0;
    GLboolean _mask[4] = {}, _on[kSwitches.size()] = {};
};
}  // namespace

DmabufPool::DmabufPool() : _i(new Impl) {}
DmabufPool::~DmabufPool() = default;
uint32_t DmabufPool::Width() const { return _i->width; }
uint32_t DmabufPool::Height() const { return _i->height; }
DmabufFormat DmabufPool::Format() const { return _i->format; }
std::vector<DmabufPool::Picture> const &DmabufPool::Pictures() const { return _i->pictures; }

DmabufPictures::DmabufPictures() : _i(std::make_shared<Impl>()) {}
DmabufPictures::~DmabufPictures() = default;

std::string DmabufPictures::RenderNode()
{
    const EGLDisplay display = eglGetCurrentDisplay();
    auto attribute = (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress("eglQueryDisplayAttribEXT");
    auto text = (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    EGLAttrib device = 0;
    if (display == EGL_NO_DISPLAY || !attribute || !text || !attribute(display, EGL_DEVICE_EXT, &device) || !device) return {};
    if (!HasWord(text((EGLDeviceEXT)device, EGL_EXTENSIONS), "EGL_EXT_device_drm_render_node")) return {};
    char const *file = text((EGLDeviceEXT)device, EGL_DRM_RENDER_NODE_FILE_EXT);
    return file ? file : "";
}

std::unique_ptr<DmabufPictures> DmabufPictures::Create(std::string const &renderNode, std::vector<DmabufFormat> const &formats,
                                                       std::string *why)
{
    std::unique_ptr<DmabufPictures> made(new DmabufPictures);
    Impl &i = *made->_i;
    if (!i.egl.Load(why) || !i.gl.Load(why)) return nullptr;
    std::string const ours = RenderNode();
    DeviceNumber here, there;
    if (!NumberOf(ours, &here)) return Fail(why, "OpenGL does not tell its graphics card"), nullptr;
    if (!NumberOf(renderNode, &there)) return Fail(why, "the app does not tell its graphics card"), nullptr;
    if (!(here == there)) return Fail(why, "the app draws on another graphics card (" + renderNode + ", here " + ours + ")"), nullptr;
    if (!i.OpenVulkan(here, why)) return nullptr;
    for (uint64_t modifier : i.egl.Drawable()) {
        const bool theirs = std::any_of(formats.begin(), formats.end(),
                                        [&](DmabufFormat const &f) { return f.fourcc == kArgb8888 && f.modifier == modifier; });
        if (theirs && i.Exports(modifier)) i.modifiers.push_back(modifier);
    }
    if (i.modifiers.empty()) return Fail(why, "no layout of pictures that OpenGL, Vulkan and the app all can use"), nullptr;
    if (!i.MakeProgram(why)) return nullptr;
    return made;
}

std::unique_ptr<DmabufPool> DmabufPictures::MakePool(uint32_t width, uint32_t height, uint32_t count, std::string *why)
{
    if (!width || !height || width > _i->mostWidth || height > _i->mostHeight) return Fail(why, "no shared pictures of this size"), nullptr;
    std::unique_ptr<DmabufPool> pool(new DmabufPool);
    pool->_i->owner = _i;
    pool->_i->width = width;
    pool->_i->height = height;
    pool->_i->memory.reserve(count);
    for (uint32_t k = 0; k < count; ++k) if (!pool->_i->AddPicture(why)) return nullptr;
    return pool;
}

bool DmabufPictures::Copy(unsigned texture, DmabufPool &pool, uint32_t picture, UniqueFd *fence, std::string *why)
{
    Gl &gl = _i->gl;
    DmabufPool::Impl &p = *pool._i;
    if (picture >= p.memory.size()) return Fail(why, "no such picture");
    auto level = [&](GLenum name) { GLint v = 0; gl.GetTextureLevelParameteriv(texture, 0, name, &v); return v; };
    if (level(GL_TEXTURE_WIDTH) != GLint(p.width) || level(GL_TEXTURE_HEIGHT) != GLint(p.height)) return Fail(why, "a picture of another size");
    const GLint format = level(GL_TEXTURE_INTERNAL_FORMAT), w = GLint(p.width), h = GLint(p.height);
    if (!p.checked) gl.TakeError();
    p.copied = true;
    {
        const SavedState saved(gl);
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, p.memory[picture].framebuffer);
        if (format == GL_RGBA8 || format == GL_SRGB8_ALPHA8) {
            // Without GL_FRAMEBUFFER_SRGB the stored numbers stay as they are.
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, _i->readFramebuffer);
            gl.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
            gl.BlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            gl.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        } else if (format == GL_RGBA16F || format == GL_RGBA32F) {
            gl.Viewport(0, 0, w, h);
            gl.PolygonMode(GL_FRONT_AND_BACK, GL_FILL);
            gl.UseProgram(_i->program);
            gl.BindVertexArray(_i->vertexArray);
            gl.BindSampler(0, 0);
            gl.BindTexture(GL_TEXTURE_2D, texture);
            gl.DrawArrays(GL_TRIANGLES, 0, 3);
        } else {
            return Fail(why, "a picture of the OpenGL format " + Hex((unsigned long long)format));
        }
    }
    if (!p.checked && gl.TakeError()) return Fail(why, "OpenGL does not copy the picture");
    p.checked = true;
    *fence = _i->Fence();
    p.last = UniqueFd(*fence ? fcntl(fence->Get(), F_DUPFD_CLOEXEC, 0) : -1);
    return true;
}
