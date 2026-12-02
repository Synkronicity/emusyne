#include "xr_quest.h"

#if defined(EMUSYNE_XR)
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <jni.h>
#include <SDL3/SDL.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "render/vk_context.h"

namespace xr {
namespace {

XrInstance instance{XR_NULL_HANDLE};
XrSystemId headset{XR_NULL_SYSTEM_ID};
XrSession session{XR_NULL_HANDLE};
XrSpace local{XR_NULL_HANDLE};
bool session_running{}, focused{}, quit{};
jobject activity{};
f32 wanted_hz{};

PFN_xrGetVulkanGraphicsRequirements2KHR get_requirements{};
PFN_xrCreateVulkanInstanceKHR create_vulkan_instance{};
PFN_xrGetVulkanGraphicsDevice2KHR get_vulkan_device{};
PFN_xrCreateVulkanDeviceKHR create_vulkan_device{};
PFN_xrEnumerateDisplayRefreshRatesFB enumerate_refresh_rates{};
PFN_xrRequestDisplayRefreshRateFB request_refresh_rate{};

struct eye {
    XrSwapchain swapchain{XR_NULL_HANDLE};
    std::vector<XrSwapchainImageVulkan2KHR> images;
    std::vector<VkImageView> views;
    bool held{};
};
std::array<eye, 2> eyes;
VkDevice device{};
u32 screen_width{}, screen_height{};
f32 screen_distance{2.f}, screen_metres{2.f};

XrFrameState frame_state{XR_TYPE_FRAME_STATE};
bool frame_open{};

enum : u32 { A, B, X, Y, MENU, LEFT_STICK, RIGHT_STICK, LEFT_CLICK, RIGHT_CLICK, LEFT_TRIGGER, RIGHT_TRIGGER,
             LEFT_GRIP, RIGHT_GRIP, AIM, CONTROLS };
struct control {
    const char *name;
    XrActionType type;
    const char *binding;
    XrAction action{XR_NULL_HANDLE};
};
std::array<control, CONTROLS> controls{{
    {"a", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/right/input/a/click"},
    {"b", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/right/input/b/click"},
    {"x", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/left/input/x/click"},
    {"y", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/left/input/y/click"},
    {"menu", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/left/input/menu/click"},
    {"left_stick", XR_ACTION_TYPE_VECTOR2F_INPUT, "/user/hand/left/input/thumbstick"},
    {"right_stick", XR_ACTION_TYPE_VECTOR2F_INPUT, "/user/hand/right/input/thumbstick"},
    {"left_stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/left/input/thumbstick/click"},
    {"right_stick_click", XR_ACTION_TYPE_BOOLEAN_INPUT, "/user/hand/right/input/thumbstick/click"},
    {"left_trigger", XR_ACTION_TYPE_FLOAT_INPUT, "/user/hand/left/input/trigger/value"},
    {"right_trigger", XR_ACTION_TYPE_FLOAT_INPUT, "/user/hand/right/input/trigger/value"},
    {"left_grip", XR_ACTION_TYPE_FLOAT_INPUT, "/user/hand/left/input/squeeze/value"},
    {"right_grip", XR_ACTION_TYPE_FLOAT_INPUT, "/user/hand/right/input/squeeze/value"},
    {"aim", XR_ACTION_TYPE_POSE_INPUT, "/user/hand/right/input/aim/pose"},
}};
XrActionSet actions{XR_NULL_HANDLE};
XrSpace aim_space{XR_NULL_HANDLE};

struct touch_state {
    bool a{}, b{}, x{}, y{}, menu{}, left_click{}, right_click{};
    XrVector2f left{}, right{};
    f32 left_trigger{}, right_trigger{}, left_grip{}, right_grip{};
} touch;

SDL_JoystickID pad_id{};
SDL_Joystick *pad{};
bool left_grip_held{}, left_grip_used{}, right_grip_held{};
u64 left_grip_since{}, white_until{};

bool check(XrResult result, const char *what) {
    if (XR_SUCCEEDED(result)) return true;
    char name[XR_MAX_RESULT_STRING_SIZE]{};
    if (instance == XR_NULL_HANDLE || XR_FAILED(xrResultToString(instance, result, name)))
        std::snprintf(name, sizeof(name), "%d", i32(result));
    std::fprintf(stderr, "[xr] %s failed: %s\n", what, name);
    return false;
}

template<typename F>
bool load(const char *name, F &function) {
    PFN_xrVoidFunction found{};
    if (!check(xrGetInstanceProcAddr(instance, name, &found), name) || !found) return false;
    function = reinterpret_cast<F>(found);
    return true;
}

XrPath path(const char *text) {
    XrPath made{XR_NULL_PATH};
    check(xrStringToPath(instance, text, &made), text);
    return made;
}

// XR_KHR_vulkan_enable2: the runtime adds what its compositor needs and picks the GPU the headset
// shows from.
const vk_context::creator through_runtime{
    nullptr,
    [](void *, const VkInstanceCreateInfo &info, VkInstance &made) -> VkResult {
        XrVulkanInstanceCreateInfoKHR create{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
        create.systemId = headset;
        create.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        create.vulkanCreateInfo = &info;
        VkResult result = VK_ERROR_INITIALIZATION_FAILED;
        if (!check(create_vulkan_instance(instance, &create, &made, &result), "xrCreateVulkanInstanceKHR"))
            return VK_ERROR_INITIALIZATION_FAILED;
        return result;
    },
    [](void *, VkInstance vulkan) -> VkPhysicalDevice {
        XrVulkanGraphicsDeviceGetInfoKHR get{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
        get.systemId = headset;
        get.vulkanInstance = vulkan;
        VkPhysicalDevice phys{};
        return check(get_vulkan_device(instance, &get, &phys), "xrGetVulkanGraphicsDevice2KHR") ? phys : VK_NULL_HANDLE;
    },
    [](void *, VkPhysicalDevice phys, const VkDeviceCreateInfo &info, VkDevice &made) -> VkResult {
        XrVulkanDeviceCreateInfoKHR create{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
        create.systemId = headset;
        create.pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
        create.vulkanPhysicalDevice = phys;
        create.vulkanCreateInfo = &info;
        VkResult result = VK_ERROR_INITIALIZATION_FAILED;
        if (!check(create_vulkan_device(instance, &create, &made, &result), "xrCreateVulkanDeviceKHR"))
            return VK_ERROR_INITIALIZATION_FAILED;
        return result;
    },
};

bool make_actions() {
    XrActionSetCreateInfo set{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::snprintf(set.actionSetName, sizeof(set.actionSetName), "pad");
    std::snprintf(set.localizedActionSetName, sizeof(set.localizedActionSetName), "Xbox pad");
    if (!check(xrCreateActionSet(instance, &set, &actions), "xrCreateActionSet")) return false;
    std::vector<XrActionSuggestedBinding> bindings;
    for (control &c : controls) {
        XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
        std::snprintf(info.actionName, sizeof(info.actionName), "%s", c.name);
        std::snprintf(info.localizedActionName, sizeof(info.localizedActionName), "%s", c.name);
        info.actionType = c.type;
        if (!check(xrCreateAction(actions, &info, &c.action), c.name)) return false;
        bindings.push_back({c.action, path(c.binding)});
    }
    XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggested.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
    suggested.countSuggestedBindings = u32(bindings.size());
    suggested.suggestedBindings = bindings.data();
    if (!check(xrSuggestInteractionProfileBindings(instance, &suggested), "xrSuggestInteractionProfileBindings"))
        return false;
    XrActionSpaceCreateInfo space{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    space.action = controls[AIM].action;
    space.poseInActionSpace.orientation.w = 1.f;
    if (!check(xrCreateActionSpace(session, &space, &aim_space), "xrCreateActionSpace")) return false;
    XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &actions;
    return check(xrAttachSessionActionSets(session, &attach), "xrAttachSessionActionSets");
}

bool attach_pad() {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.button_mask = (1u << (SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1)) - 1;
    desc.name = "Touch controllers";
    pad_id = SDL_AttachVirtualJoystick(&desc);
    pad = pad_id ? SDL_OpenJoystick(pad_id) : nullptr;
    if (!pad) {
        std::fprintf(stderr, "[xr] the controllers' pad could not be made: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    return true;
}

void choose_refresh_rate() {
    if (!enumerate_refresh_rates || !request_refresh_rate) return;
    u32 count = 0;
    if (XR_FAILED(enumerate_refresh_rates(session, 0, &count, nullptr)) || !count) return;
    std::vector<f32> rates(count);
    if (XR_FAILED(enumerate_refresh_rates(session, count, &count, rates.data()))) return;
    std::string offered;
    for (f32 rate : rates) offered += std::to_string(i32(rate + 0.5f)) + " ";
    f32 best = 0.f;
    for (f32 rate : rates)
        if (rate <= wanted_hz + 0.5f && rate > best) best = rate;
    if (wanted_hz > 0.f && best > 0.f && check(request_refresh_rate(session, best), "xrRequestDisplayRefreshRateFB"))
        std::fprintf(stderr, "[xr] display at %.0f Hz (offered %s)\n", best, offered.c_str());
    else
        std::fprintf(stderr, "[xr] display at the runtime's rate (offered %s)\n", offered.c_str());
}

bool held(u32 which) {
    XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
    get.action = controls[which].action;
    XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(session, &get, &state)) && state.isActive && state.currentState;
}

f32 amount(u32 which) {
    XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
    get.action = controls[which].action;
    XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(xrGetActionStateFloat(session, &get, &state)) && state.isActive ? state.currentState : 0.f;
}

XrVector2f stick(u32 which) {
    XrActionStateGetInfo get{XR_TYPE_ACTION_STATE_GET_INFO};
    get.action = controls[which].action;
    XrActionStateVector2f state{XR_TYPE_ACTION_STATE_VECTOR2F};
    return XR_SUCCEEDED(xrGetActionStateVector2f(session, &get, &state)) && state.isActive ? state.currentState
                                                                                             : XrVector2f{};
}

void read_controllers() {
    touch = {};
    if (!focused) return; // the runtime's own menus have the controllers
    const XrActiveActionSet active{actions, XR_NULL_PATH};
    XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
    sync.countActiveActionSets = 1;
    sync.activeActionSets = &active;
    if (XR_FAILED(xrSyncActions(session, &sync))) return;
    touch.a = held(A);
    touch.b = held(B);
    touch.x = held(X);
    touch.y = held(Y);
    touch.menu = held(MENU);
    touch.left_click = held(LEFT_CLICK);
    touch.right_click = held(RIGHT_CLICK);
    touch.left = stick(LEFT_STICK);
    touch.right = stick(RIGHT_STICK);
    touch.left_trigger = amount(LEFT_TRIGGER);
    touch.right_trigger = amount(RIGHT_TRIGGER);
    touch.left_grip = amount(LEFT_GRIP);
    touch.right_grip = amount(RIGHT_GRIP);
}

// v turned by the orientation q: v + 2 q.xyz x (q.xyz x v + q.w v).
XrVector3f rotate(const XrQuaternionf &q, const XrVector3f &v) {
    const XrVector3f c{q.y * v.z - q.z * v.y + q.w * v.x, q.z * v.x - q.x * v.z + q.w * v.y,
                       q.x * v.y - q.y * v.x + q.w * v.z};
    return {v.x + 2.f * (q.y * c.z - q.z * c.y), v.y + 2.f * (q.z * c.x - q.x * c.z),
            v.z + 2.f * (q.x * c.y - q.y * c.x)};
}

void locate_pointer(pointer_state &pointer) {
    if (!focused || aim_space == XR_NULL_HANDLE) return;
    XrSpaceLocation where{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(aim_space, local, frame_state.predictedDisplayTime, &where))) return;
    const XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if ((where.locationFlags & valid) != valid) return;
    const XrVector3f from = where.pose.position, ahead = rotate(where.pose.orientation, {0.f, 0.f, -1.f});
    if (ahead.z > -1e-4f) return;
    const f32 t = (-screen_distance - from.z) / ahead.z;
    if (t <= 0.f) return;
    const f32 tall = screen_metres * f32(screen_height) / f32(screen_width);
    const f32 u = (from.x + t * ahead.x) / screen_metres + 0.5f, v = 0.5f - (from.y + t * ahead.y) / tall;
    if (u < 0.f || u > 1.f || v < 0.f || v > 1.f) return;
    pointer.valid = true;
    pointer.x = u * f32(screen_width);
    pointer.y = v * f32(screen_height);
}

Sint16 axis(f32 value) { return Sint16(std::clamp(value, -1.f, 1.f) * 32767.f); }
// SDL_SetJoystickVirtualAxis: a trigger's travel over the axis's whole range, at rest its least.
Sint16 trigger(f32 value) { return Sint16(std::clamp(value, 0.f, 1.f) * 65535.f - 32768.f); }

} // namespace

bool start(vk_context &vk, f32 refresh_hz) {
    wanted_hz = refresh_hz;
    auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
    JavaVM *vm{};
    if (!env || env->GetJavaVM(&vm) != JNI_OK || !vm) {
        std::fprintf(stderr, "[xr] no Java VM\n");
        return false;
    }
    if (!activity) {
        auto local_activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (!local_activity) {
            std::fprintf(stderr, "[xr] no activity\n");
            return false;
        }
        activity = env->NewGlobalRef(local_activity);
        env->DeleteLocalRef(local_activity);
    }
    PFN_xrInitializeLoaderKHR initialize_loader{};
    if (!check(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                     reinterpret_cast<PFN_xrVoidFunction *>(&initialize_loader)),
               "xrInitializeLoaderKHR") || !initialize_loader)
        return false;
    XrLoaderInitInfoAndroidKHR loader{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loader.applicationVM = vm;
    loader.applicationContext = activity;
    if (!check(initialize_loader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR *>(&loader)),
               "xrInitializeLoaderKHR"))
        return false;

    u32 count = 0;
    if (!check(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr), "xrEnumerateInstanceExtensionProperties"))
        return false;
    std::vector<XrExtensionProperties> offered(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, offered.data());
    const auto has = [&](const char *name) {
        return std::any_of(offered.begin(), offered.end(),
                           [name](const XrExtensionProperties &e) { return !std::strcmp(e.extensionName, name); });
    };
    std::vector<const char *> extensions{XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
                                         XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    for (const char *needed : extensions)
        if (!has(needed)) {
            std::fprintf(stderr, "[xr] the runtime has no %s\n", needed);
            return false;
        }
    const bool refresh_rates = has(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    if (refresh_rates) extensions.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);

    XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    android.applicationVM = vm;
    android.applicationActivity = activity;
    XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
    create.next = &android;
    std::snprintf(create.applicationInfo.applicationName, sizeof(create.applicationInfo.applicationName), "Emusyne");
    std::snprintf(create.applicationInfo.engineName, sizeof(create.applicationInfo.engineName), "emusyne");
    create.applicationInfo.applicationVersion = 1;
    create.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    create.enabledExtensionCount = u32(extensions.size());
    create.enabledExtensionNames = extensions.data();
    if (!check(xrCreateInstance(&create, &instance), "xrCreateInstance")) return false;
    XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(instance, &properties)))
        std::fprintf(stderr, "[xr] runtime %s %u.%u.%u\n", properties.runtimeName,
                     u32(XR_VERSION_MAJOR(properties.runtimeVersion)),
                     u32(XR_VERSION_MINOR(properties.runtimeVersion)),
                     u32(XR_VERSION_PATCH(properties.runtimeVersion)));

    XrSystemGetInfo get{XR_TYPE_SYSTEM_GET_INFO};
    get.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!check(xrGetSystem(instance, &get, &headset), "xrGetSystem")) return false;
    if (!load("xrGetVulkanGraphicsRequirements2KHR", get_requirements) ||
        !load("xrCreateVulkanInstanceKHR", create_vulkan_instance) ||
        !load("xrGetVulkanGraphicsDevice2KHR", get_vulkan_device) ||
        !load("xrCreateVulkanDeviceKHR", create_vulkan_device))
        return false;
    if (refresh_rates) {
        load("xrEnumerateDisplayRefreshRatesFB", enumerate_refresh_rates);
        load("xrRequestDisplayRefreshRateFB", request_refresh_rate);
    }
    // Asked before the session, as the extension wants.
    XrGraphicsRequirementsVulkan2KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    if (!check(get_requirements(instance, headset, &requirements), "xrGetVulkanGraphicsRequirements2KHR")) return false;
    vk.made_by = &through_runtime;
    return true;
}

bool begin(vk_context &vk, u32 width, u32 height, VkFormat &format, u32 &images) {
    device = vk.device;
    screen_width = width;
    screen_height = height;
    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = vk.instance;
    binding.physicalDevice = vk.phys;
    binding.device = vk.device;
    binding.queueFamilyIndex = vk.queue_family;
    binding.queueIndex = 0;
    XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
    create.next = &binding;
    create.systemId = headset;
    if (!check(xrCreateSession(instance, &create, &session), "xrCreateSession")) return false;
    XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    space.poseInReferenceSpace.orientation.w = 1.f;
    if (!check(xrCreateReferenceSpace(session, &space, &local), "xrCreateReferenceSpace")) return false;

    // The game's pixels and the GUI's colours are sRGB already: an sRGB image drawn through a UNORM view
    // takes them unconverted, and the compositor shows them as they are.
    u32 count = 0;
    if (!check(xrEnumerateSwapchainFormats(session, 0, &count, nullptr), "xrEnumerateSwapchainFormats")) return false;
    std::vector<int64_t> formats(count);
    xrEnumerateSwapchainFormats(session, count, &count, formats.data());
    if (formats.empty()) {
        std::fprintf(stderr, "[xr] the runtime offers no swapchain format\n");
        return false;
    }
    struct choice { VkFormat image, view; };
    choice chosen{VkFormat(formats[0]), VkFormat(formats[0])};
    bool srgb = false;
    for (const choice c : {choice{VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM},
                           choice{VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM}})
        if (!srgb && std::find(formats.begin(), formats.end(), int64_t(c.image)) != formats.end()) {
            chosen = c;
            srgb = true;
        }
    if (!srgb) std::fprintf(stderr, "[xr] no sRGB swapchain format: colours may look off\n");
    format = chosen.view;
    images = 0;
    for (eye &e : eyes) {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | (srgb ? XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT : 0);
        info.format = chosen.image;
        info.sampleCount = 1;
        info.width = width;
        info.height = height;
        info.faceCount = info.arraySize = info.mipCount = 1;
        if (!check(xrCreateSwapchain(session, &info, &e.swapchain), "xrCreateSwapchain")) return false;
        u32 made = 0;
        xrEnumerateSwapchainImages(e.swapchain, 0, &made, nullptr);
        e.images.assign(made, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        if (!check(xrEnumerateSwapchainImages(e.swapchain, made, &made,
                                              reinterpret_cast<XrSwapchainImageBaseHeader *>(e.images.data())),
                   "xrEnumerateSwapchainImages"))
            return false;
        for (const XrSwapchainImageVulkan2KHR &image : e.images) {
            VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            view.image = image.image;
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = chosen.view;
            view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView viewed{};
            if (vkCreateImageView(device, &view, nullptr, &viewed) != VK_SUCCESS) {
                std::fprintf(stderr, "[xr] a swapchain image's view could not be made\n");
                return false;
            }
            e.views.push_back(viewed);
        }
        images = std::max(images, made);
    }
    std::fprintf(stderr, "[xr] session: a %ux%u screen an eye (format %d, drawn as %d), %u images\n", width, height,
                 i32(chosen.image), i32(chosen.view), images);
    return make_actions() && attach_pad();
}

bool poll() {
    while (instance != XR_NULL_HANDLE) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        if (xrPollEvent(instance, &event) != XR_SUCCESS) break;
        if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            std::fprintf(stderr, "[xr] the runtime is going away\n");
            quit = true;
        } else if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto &changed = reinterpret_cast<const XrEventDataSessionStateChanged &>(event);
            std::fprintf(stderr, "[xr] session state %d\n", i32(changed.state));
            focused = changed.state == XR_SESSION_STATE_FOCUSED;
            if (changed.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo begin_info{XR_TYPE_SESSION_BEGIN_INFO};
                begin_info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                session_running = check(xrBeginSession(session, &begin_info), "xrBeginSession");
                if (session_running) choose_refresh_rate();
            } else if (changed.state == XR_SESSION_STATE_STOPPING) {
                check(xrEndSession(session), "xrEndSession");
                session_running = false;
            } else if (changed.state == XR_SESSION_STATE_EXITING || changed.state == XR_SESSION_STATE_LOSS_PENDING) {
                session_running = false;
                quit = true;
            }
        }
    }
    return !quit;
}

bool running() { return session_running; }

bool frame_begin(pointer_state &pointer, bool &draw) {
    pointer = {};
    draw = false;
    if (!session_running) return false;
    frame_state = {XR_TYPE_FRAME_STATE};
    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    if (!check(xrWaitFrame(session, &wait, &frame_state), "xrWaitFrame")) return false;
    XrFrameBeginInfo begin_info{XR_TYPE_FRAME_BEGIN_INFO};
    if (!check(xrBeginFrame(session, &begin_info), "xrBeginFrame")) return false;
    frame_open = true;
    draw = frame_state.shouldRender;
    read_controllers();
    locate_pointer(pointer);
    pointer.trigger = touch.right_trigger > 0.5f;
    return true;
}

void update_pad(bool pointer_over_ui) {
    if (!pad) return;
    const u64 now = SDL_GetTicks();
    const bool left_grip = left_grip_held ? touch.left_grip > 0.35f : touch.left_grip > 0.65f;
    if (left_grip && !left_grip_held) {
        left_grip_since = now;
        left_grip_used = false;
    }
    if (left_grip && (std::fabs(touch.left.x) > 0.5f || std::fabs(touch.left.y) > 0.5f || touch.menu))
        left_grip_used = true;
    if (!left_grip && left_grip_held && !left_grip_used && now - left_grip_since < 250) white_until = now + 100;
    left_grip_held = left_grip;
    right_grip_held = right_grip_held ? touch.right_grip > 0.35f : touch.right_grip > 0.65f;

    const auto button = [](SDL_GamepadButton which, bool down) { SDL_SetJoystickVirtualButton(pad, which, down); };
    button(SDL_GAMEPAD_BUTTON_SOUTH, touch.a);
    button(SDL_GAMEPAD_BUTTON_EAST, touch.b);
    button(SDL_GAMEPAD_BUTTON_WEST, touch.x);
    button(SDL_GAMEPAD_BUTTON_NORTH, touch.y);
    button(SDL_GAMEPAD_BUTTON_START, touch.menu && !left_grip);
    button(SDL_GAMEPAD_BUTTON_BACK, touch.menu && left_grip);
    button(SDL_GAMEPAD_BUTTON_LEFT_STICK, touch.left_click);
    button(SDL_GAMEPAD_BUTTON_RIGHT_STICK, touch.right_click);
    button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, now < white_until); // White
    button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, right_grip_held); // Black
    button(SDL_GAMEPAD_BUTTON_DPAD_UP, left_grip && touch.left.y > 0.5f);
    button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, left_grip && touch.left.y < -0.5f);
    button(SDL_GAMEPAD_BUTTON_DPAD_LEFT, left_grip && touch.left.x < -0.5f);
    button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, left_grip && touch.left.x > 0.5f);
    // SDL's sticks point down for +y, OpenXR's up.
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_LEFTX, left_grip ? 0 : axis(touch.left.x));
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_LEFTY, left_grip ? 0 : axis(-touch.left.y));
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX, axis(touch.right.x));
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY, axis(-touch.right.y));
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, trigger(touch.left_trigger));
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
                               trigger(pointer_over_ui ? 0.f : touch.right_trigger));
}

bool acquire(eye_target out[2]) {
    for (u32 i = 0; i < 2; ++i) {
        eye &e = eyes[i];
        XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        u32 index = 0;
        if (!check(xrAcquireSwapchainImage(e.swapchain, &acquire_info, &index), "xrAcquireSwapchainImage"))
            return false;
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = XR_INFINITE_DURATION;
        if (!check(xrWaitSwapchainImage(e.swapchain, &wait), "xrWaitSwapchainImage")) return false;
        e.held = true;
        out[i] = {e.images[index].image, e.views[index]};
    }
    return true;
}

void frame_end(bool drawn) {
    bool shown = drawn;
    for (eye &e : eyes) {
        if (e.held) {
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            check(xrReleaseSwapchainImage(e.swapchain, &release), "xrReleaseSwapchainImage");
        } else {
            shown = false;
        }
        e.held = false;
    }
    if (!frame_open) return;
    frame_open = false;
    std::array<XrCompositionLayerQuad, 2> quads{};
    std::array<const XrCompositionLayerBaseHeader *, 2> layers{};
    u32 count = 0;
    if (shown && frame_state.shouldRender) {
        for (u32 i = 0; i < 2; ++i) {
            XrCompositionLayerQuad &quad = quads[i];
            quad.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
            quad.space = local;
            quad.eyeVisibility = i ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
            quad.subImage.swapchain = eyes[i].swapchain;
            quad.subImage.imageRect = {{0, 0}, {i32(screen_width), i32(screen_height)}};
            quad.pose.orientation.w = 1.f;
            quad.pose.position = {0.f, 0.f, -screen_distance};
            quad.size = {screen_metres, screen_metres * f32(screen_height) / f32(screen_width)};
            layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&quad);
        }
    }
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = frame_state.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    end.layerCount = count;
    end.layers = layers.data();
    check(xrEndFrame(session, &end), "xrEndFrame");
}

void set_screen(f32 distance, f32 width) {
    screen_distance = std::clamp(distance, 0.5f, 20.f);
    screen_metres = std::clamp(width, 0.25f, 30.f);
}

void stop() {
    for (eye &e : eyes) {
        for (VkImageView view : e.views) vkDestroyImageView(device, view, nullptr);
        e.views.clear();
        e.images.clear();
        if (e.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(e.swapchain);
        e.swapchain = XR_NULL_HANDLE;
    }
    if (pad) SDL_CloseJoystick(pad);
    if (pad_id) SDL_DetachVirtualJoystick(pad_id);
    pad = nullptr;
    pad_id = 0;
    if (aim_space != XR_NULL_HANDLE) xrDestroySpace(aim_space);
    if (local != XR_NULL_HANDLE) xrDestroySpace(local);
    if (actions != XR_NULL_HANDLE) xrDestroyActionSet(actions);
    if (session != XR_NULL_HANDLE) xrDestroySession(session);
    if (instance != XR_NULL_HANDLE) xrDestroyInstance(instance);
    aim_space = local = XR_NULL_HANDLE;
    actions = XR_NULL_HANDLE;
    session = XR_NULL_HANDLE;
    instance = XR_NULL_HANDLE;
    session_running = focused = false;
    if (activity) {
        if (auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv())) env->DeleteGlobalRef(activity);
        activity = nullptr;
    }
}

bool on_headset() {
    static const bool present = [] {
        auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
        auto activity = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
        if (!activity) return false;
        jclass type = env->GetObjectClass(activity);
        jmethodID method = type ? env->GetMethodID(type, "isHeadset", "()Z") : nullptr;
        const bool found = method && env->CallBooleanMethod(activity, method);
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (type) env->DeleteLocalRef(type);
        env->DeleteLocalRef(activity);
        return found;
    }();
    return present;
}

bool open_headset_activity(const std::vector<std::string> &args) {
    auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
    auto flat = env ? static_cast<jobject>(SDL_GetAndroidActivity()) : nullptr;
    if (!flat) return false;
    bool opened = false;
    jclass type = env->GetObjectClass(flat);
    jmethodID open = type ? env->GetMethodID(type, "openHeadset", "([Ljava/lang/String;)V") : nullptr;
    jclass text = open ? env->FindClass("java/lang/String") : nullptr;
    jobjectArray list = text ? env->NewObjectArray(jsize(args.size()), text, nullptr) : nullptr;
    if (list) {
        for (size_t i = 0; i < args.size(); ++i) {
            jstring arg = env->NewStringUTF(args[i].c_str());
            env->SetObjectArrayElement(list, jsize(i), arg);
            env->DeleteLocalRef(arg);
        }
        env->CallVoidMethod(flat, open, list);
        opened = !env->ExceptionCheck();
    }
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    }
    if (list) env->DeleteLocalRef(list);
    if (text) env->DeleteLocalRef(text);
    if (type) env->DeleteLocalRef(type);
    env->DeleteLocalRef(flat);
    if (!opened) std::fprintf(stderr, "[xr] the headset's activity could not be started\n");
    return opened;
}

} // namespace xr
#endif
