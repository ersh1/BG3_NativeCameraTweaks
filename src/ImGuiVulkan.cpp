#include "ImGuiRenderer.h"

#define VK_USE_PLATFORM_WIN32_KHR
#include <imgui_impl_vulkan.h>
#include <MinHook.h>

#include "MenuHDR10.h"
#include "MenuSCRGB.h"
#include "MenuSRGB.h"

namespace
{
	struct Surface
	{
		VkInstance instance;
		HWND window;
	};

	struct Device
	{
		VkPhysicalDevice physical;
		std::unordered_map<VkQueue, uint32_t> graphicsQueues;
	};

	struct Swapchain
	{
		VkDevice device;
		Surface surface;
		VkExtent2D extent;
		VkFormat format;
		VkColorSpaceKHR colorSpace;
	};

	struct Image
	{
		VkImageView view{};
		VkFramebuffer framebuffer{};
		VkSemaphore ready{};
	};

	struct Frame
	{
		VkCommandBuffer commands{};
		VkFence complete{};
	};

	std::mutex stateLock;
	HMODULE vulkanLoader{};
	std::unordered_map<VkSurfaceKHR, Surface> surfaces;
	std::unordered_map<VkDevice, Device> devices;
	std::unordered_map<VkSwapchainKHR, Swapchain> chains;

	// A single ImGui context follows the game's active presentation window.
	struct Overlay
	{
		VkSwapchainKHR chain{};
		VkDevice device{};
		VkQueue queue{};
		VkExtent2D extent{};
		VkRenderPass pass{};
		VkCommandPool pool{};
		std::vector<Image> images;
		std::vector<Frame> frames;
		size_t nextFrame{};
		HWND window{};
		bool rendererReady{};

		void Release()
		{
			if (queue) vkQueueWaitIdle(queue);
			if (rendererReady) ImGui_ImplVulkan_Shutdown();
			if (window) ImGuiRenderer::ShutdownWindow();
			if (pool) vkDestroyCommandPool(device, pool, nullptr);
			for (auto& frame : frames) {
				if (frame.complete) vkDestroyFence(device, frame.complete, nullptr);
			}
			for (auto& image : images) {
				if (image.ready) vkDestroySemaphore(device, image.ready, nullptr);
				if (image.framebuffer) vkDestroyFramebuffer(device, image.framebuffer, nullptr);
				if (image.view) vkDestroyImageView(device, image.view, nullptr);
			}
			if (pass) vkDestroyRenderPass(device, pass, nullptr);
			*this = {};
		}

		bool CreatePass(VkFormat format)
		{
			VkAttachmentDescription color{};
			color.format = format;
			color.samples = VK_SAMPLE_COUNT_1_BIT;
			color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			color.initialLayout = color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
			VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
			VkSubpassDescription subpass{};
			subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
			subpass.colorAttachmentCount = 1;
			subpass.pColorAttachments = &ref;
			VkSubpassDependency dependency{};
			dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
			dependency.dstSubpass = 0;
			dependency.srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			dependency.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
			dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			VkRenderPassCreateInfo info{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
			info.attachmentCount = info.subpassCount = info.dependencyCount = 1;
			info.pAttachments = &color;
			info.pSubpasses = &subpass;
			info.pDependencies = &dependency;
			return vkCreateRenderPass(device, &info, nullptr, &pass) == VK_SUCCESS;
		}

		bool CreateFrames(uint32_t family, VkFormat format)
		{
			uint32_t count = 0;
			if (vkGetSwapchainImagesKHR(device, chain, &count, nullptr) != VK_SUCCESS || count < 2) return false;
			std::vector<VkImage> buffers(count);
			if (vkGetSwapchainImagesKHR(device, chain, &count, buffers.data()) != VK_SUCCESS) return false;
			VkCommandPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
			poolInfo.queueFamilyIndex = family;
			poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
			if (vkCreateCommandPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS) return false;

			frames.resize(count);
			images.resize(count);
			for (uint32_t i = 0; i < count; ++i) {
				auto& image = images[i];
				auto& frame = frames[i];
				VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
				view.image = buffers[i];
				view.viewType = VK_IMAGE_VIEW_TYPE_2D;
				view.format = format;
				view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
				if (vkCreateImageView(device, &view, nullptr, &image.view) != VK_SUCCESS) return false;

				VkFramebufferCreateInfo fb{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
				fb.renderPass = pass;
				fb.attachmentCount = fb.layers = 1;
				fb.pAttachments = &image.view;
				fb.width = extent.width;
				fb.height = extent.height;
				if (vkCreateFramebuffer(device, &fb, nullptr, &image.framebuffer) != VK_SUCCESS) return false;

				VkCommandBufferAllocateInfo alloc{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
				alloc.commandPool = pool;
				alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
				alloc.commandBufferCount = 1;
				if (vkAllocateCommandBuffers(device, &alloc, &frame.commands) != VK_SUCCESS) return false;
				VkSemaphoreCreateInfo sem{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
				if (vkCreateSemaphore(device, &sem, nullptr, &image.ready) != VK_SUCCESS) return false;
				VkFenceCreateInfo fence{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
				fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
				if (vkCreateFence(device, &fence, nullptr, &frame.complete) != VK_SUCCESS) return false;
			}
			return true;
		}

		bool Init(VkSwapchainKHR handle, const Swapchain& desc, VkQueue presentQueue)
		{
			const auto gpu = devices.find(desc.device);
			if (gpu == devices.end()) return false;
			const auto family = gpu->second.graphicsQueues.find(presentQueue);
			if (family == gpu->second.graphicsQueues.end()) return false;
			chain = handle;
			queue = presentQueue;
			device = desc.device;
			extent = desc.extent;
			if (!CreatePass(desc.format) || !CreateFrames(family->second, desc.format)) return false;

			if (!ImGuiRenderer::InitWindow(desc.surface.window)) return false;
			window = desc.surface.window;
			ImGui_ImplVulkan_InitInfo info{};
			info.ApiVersion = VK_API_VERSION_1_0;
			info.Instance = desc.surface.instance;
			info.PhysicalDevice = gpu->second.physical;
			info.Device = device;
			info.Queue = queue;
			info.QueueFamily = family->second;
			info.DescriptorPoolSize = 16;
			info.PipelineInfoMain.RenderPass = pass;
			info.MinImageCount = 2;
			info.ImageCount = static_cast<uint32_t>(images.size());
			info.CheckVkResultFn = [](VkResult result) {
				if (result < 0) {
					WARN("ImGui Vulkan error: {}", static_cast<int>(result))
				}
			};
			auto setShader = [&](const auto& code) {
				auto& shader = info.CustomShaderFragCreateInfo;
				shader.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
				shader.codeSize = sizeof(code);
				shader.pCode = code;
			};
			if (desc.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
				setShader(MenuHDR10);
			} else if (desc.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) {
				setShader(MenuSCRGB);
			} else if (desc.format == VK_FORMAT_B8G8R8A8_SRGB || desc.format == VK_FORMAT_R8G8B8A8_SRGB ||
			           desc.format == VK_FORMAT_A8B8G8R8_SRGB_PACK32) {
				setShader(MenuSRGB);
			}
			rendererReady = ImGui_ImplVulkan_Init(&info);
			if (rendererReady) {
				INFO("Vulkan menu ready: {}x{}, format {}, color space {}", extent.width, extent.height,
					static_cast<int>(desc.format), static_cast<int>(desc.colorSpace))
			}
			return rendererReady;
		}

		bool Submit(const VkPresentInfoKHR& present, uint32_t index, VkSemaphore& ready)
		{
			const ImVec2 size(static_cast<float>(extent.width), static_cast<float>(extent.height));
			if (!ImGuiRenderer::DrawFrame(size, ImGui_ImplVulkan_NewFrame)) return true;
			ImGui::Render();

			// ImGui cycles its vertex buffers once per draw. Presentation semaphores
			// instead belong to the acquired image, which can arrive out of order.
			auto& frame = frames[nextFrame];
			auto& image = images[index];
			if (vkWaitForFences(device, 1, &frame.complete, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return false;
			if (vkResetCommandBuffer(frame.commands, 0) != VK_SUCCESS) return false;
			VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
			begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			if (vkBeginCommandBuffer(frame.commands, &begin) != VK_SUCCESS) return false;
			VkRenderPassBeginInfo render{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
			render.renderPass = pass;
			render.framebuffer = image.framebuffer;
			render.renderArea.extent = extent;
			vkCmdBeginRenderPass(frame.commands, &render, VK_SUBPASS_CONTENTS_INLINE);
			ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), frame.commands);
			vkCmdEndRenderPass(frame.commands);
			if (vkEndCommandBuffer(frame.commands) != VK_SUCCESS) return false;

			// Consume the game's waits exactly once, then present waits on our work.
			std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
			VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
			submit.waitSemaphoreCount = present.waitSemaphoreCount;
			submit.pWaitSemaphores = present.pWaitSemaphores;
			submit.pWaitDstStageMask = stages.data();
			submit.commandBufferCount = submit.signalSemaphoreCount = 1;
			submit.pCommandBuffers = &frame.commands;
			submit.pSignalSemaphores = &image.ready;
			if (vkResetFences(device, 1, &frame.complete) != VK_SUCCESS) return false;
			if (vkQueueSubmit(queue, 1, &submit, frame.complete) != VK_SUCCESS) return false;
			ready = image.ready;
			nextFrame = (nextFrame + 1) % frames.size();
			return true;
		}
	} overlay;

	PFN_vkCreateWin32SurfaceKHR createSurface;
	PFN_vkDestroySurfaceKHR destroySurface;
	PFN_vkCreateDevice createDevice;
	PFN_vkDestroyDevice destroyDevice;
	PFN_vkCreateSwapchainKHR createChain;
	PFN_vkDestroySwapchainKHR destroyChain;
	PFN_vkQueuePresentKHR present;
	PFN_vkGetInstanceProcAddr getInstanceProc;
	PFN_vkGetDeviceProcAddr getDeviceProc;

	VkResult VKAPI_CALL CreateSurface(VkInstance instance, const VkWin32SurfaceCreateInfoKHR* info,
		const VkAllocationCallbacks* allocator, VkSurfaceKHR* surface)
	{
		const auto result = createSurface(instance, info, allocator, surface);
		if (result == VK_SUCCESS) {
			std::lock_guard guard(stateLock);
			surfaces[*surface] = { instance, info->hwnd };
		}
		return result;
	}

	void VKAPI_CALL DestroySurface(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* allocator)
	{
		{
			std::lock_guard guard(stateLock);
			surfaces.erase(surface);
		}
		destroySurface(instance, surface, allocator);
	}

	VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
		const VkAllocationCallbacks* allocator, VkDevice* device)
	{
		const auto result = createDevice(physical, info, allocator, device);
		if (result != VK_SUCCESS) return result;

		Device gpu{ physical };
		uint32_t count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
		std::vector<VkQueueFamilyProperties> families(count);
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
		for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i) {
			const auto& request = info->pQueueCreateInfos[i];
			const auto family = request.queueFamilyIndex;
			if (request.flags || family >= count || !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
			for (uint32_t j = 0; j < request.queueCount; ++j) {
				VkQueue queue{};
				vkGetDeviceQueue(*device, family, j, &queue);
				gpu.graphicsQueues.emplace(queue, family);
			}
		}
		std::lock_guard guard(stateLock);
		devices[*device] = std::move(gpu);
		return result;
	}

	void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
	{
		{
			std::lock_guard guard(stateLock);
			if (device && overlay.device == device) overlay.Release();
			std::erase_if(chains, [device](const auto& entry) { return entry.second.device == device; });
			devices.erase(device);
		}
		destroyDevice(device, allocator);
	}

	VkResult VKAPI_CALL CreateChain(VkDevice device, const VkSwapchainCreateInfoKHR* info,
		const VkAllocationCallbacks* allocator, VkSwapchainKHR* chain)
	{
		const auto result = createChain(device, info, allocator, chain);
		if (result == VK_SUCCESS) {
			std::lock_guard guard(stateLock);
			const auto surface = surfaces.find(info->surface);
			if (surface != surfaces.end() && devices.contains(device) &&
			    (info->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && info->imageArrayLayers == 1) {
				chains[*chain] = { device, surface->second, info->imageExtent, info->imageFormat, info->imageColorSpace };
			} else {
				WARN("Skipping Vulkan swapchain: missing device, Win32 surface or color attachment support")
			}
		}
		return result;
	}

	void VKAPI_CALL DestroyChain(VkDevice device, VkSwapchainKHR chain, const VkAllocationCallbacks* allocator)
	{
		{
			std::lock_guard guard(stateLock);
			if (chain && overlay.chain == chain) overlay.Release();
			chains.erase(chain);
		}
		destroyChain(device, chain, allocator);
	}

	VkResult VKAPI_CALL Present(VkQueue queue, const VkPresentInfoKHR* info)
	{
		VkSemaphore ready{};
		{
			std::lock_guard guard(stateLock);
			for (uint32_t i = 0; i < info->swapchainCount; ++i) {
				auto it = chains.find(info->pSwapchains[i]);
				if (it == chains.end()) continue;
				if (overlay.chain != it->first) {
					if (overlay.window && it->second.surface.window != overlay.window) continue;
					overlay.Release();
					if (!overlay.Init(it->first, it->second, queue)) {
						WARN("Vulkan menu initialization failed. Skipping this swapchain.")
						overlay.Release();
						chains.erase(it);
						continue;
					}
				}
				if (overlay.queue == queue && info->pImageIndices[i] < overlay.images.size() &&
				    !overlay.Submit(*info, info->pImageIndices[i], ready)) {
					WARN("Vulkan menu submission failed. Skipping this swapchain.")
					overlay.Release();
					chains.erase(it);
				}
				break;
			}
		}
		if (!ready) return present(queue, info);
		auto updated = *info;
		updated.waitSemaphoreCount = 1;
		updated.pWaitSemaphores = &ready;
		return present(queue, &updated);
	}

	// Vulkan applications can import loader exports or retrieve dispatch
	// pointers at runtime. Route only supported commands through our hooks.
	PFN_vkVoidFunction Lookup(const char* name, PFN_vkVoidFunction original)
	{
		if (!original) return nullptr;
		const std::string_view command(name);
		if (command == "vkCreateDevice") return reinterpret_cast<PFN_vkVoidFunction>(CreateDevice);
		if (command == "vkDestroyDevice") return reinterpret_cast<PFN_vkVoidFunction>(DestroyDevice);
		if (command == "vkCreateWin32SurfaceKHR") return reinterpret_cast<PFN_vkVoidFunction>(CreateSurface);
		if (command == "vkDestroySurfaceKHR") return reinterpret_cast<PFN_vkVoidFunction>(DestroySurface);
		if (command == "vkCreateSwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(CreateChain);
		if (command == "vkDestroySwapchainKHR") return reinterpret_cast<PFN_vkVoidFunction>(DestroyChain);
		if (command == "vkQueuePresentKHR") return reinterpret_cast<PFN_vkVoidFunction>(Present);
		return original;
	}

	PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice device, const char* name)
	{
		return Lookup(name, getDeviceProc(device, name));
	}

	PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance instance, const char* name)
	{
		const auto original = getInstanceProc(instance, name);
		if (original && std::string_view(name) == "vkGetDeviceProcAddr") {
			return reinterpret_cast<PFN_vkVoidFunction>(DeviceProc);
		}
		return Lookup(name, original);
	}
}

void ImGuiRenderer::InitVulkan()
{
	const auto loader = LoadLibraryW(L"vulkan-1.dll");
	if (!loader || MH_Initialize() != MH_OK) {
		if (loader) FreeLibrary(loader);
		WARN("Could not initialize Vulkan menu hooks")
		return;
	}
	auto install = [loader]<typename T>(const char* name, T hook, T& original) {
		const auto target = GetProcAddress(loader, name);
		const auto status = MH_CreateHook(target, hook, reinterpret_cast<void**>(&original));
		if (status != MH_OK) {
			WARN("Vulkan menu hook {} failed: {}", name, MH_StatusToString(status))
		}
		return status == MH_OK;
	};
	if (!install("vkCreateDevice", CreateDevice, createDevice) ||
	    !install("vkDestroyDevice", DestroyDevice, destroyDevice) ||
	    !install("vkCreateWin32SurfaceKHR", CreateSurface, createSurface) ||
	    !install("vkDestroySurfaceKHR", DestroySurface, destroySurface) ||
	    !install("vkCreateSwapchainKHR", CreateChain, createChain) ||
	    !install("vkDestroySwapchainKHR", DestroyChain, destroyChain) ||
	    !install("vkQueuePresentKHR", Present, present) ||
	    !install("vkGetInstanceProcAddr", InstanceProc, getInstanceProc) ||
	    !install("vkGetDeviceProcAddr", DeviceProc, getDeviceProc) ||
	    MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
		MH_Uninitialize();
		FreeLibrary(loader);
		WARN("Vulkan menu unavailable")
		return;
	}
	vulkanLoader = loader;
	INFO("Vulkan menu hooks installed")
}

void ImGuiRenderer::ShutdownVulkan()
{
	if (!vulkanLoader) return;
	std::lock_guard guard(stateLock);
	overlay.Release();
	chains.clear();
	devices.clear();
	surfaces.clear();
	FreeLibrary(vulkanLoader);
	vulkanLoader = nullptr;
}
