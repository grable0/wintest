// vk.c — Vulkan capture probe: an SDL window with a hand-rolled Vulkan
// swapchain; every frame clears the color attachment to an animated hue, so
// the window is pure Vulkan output with nothing GDI-shaped mixed in.
// Title: "gfx - vulkan". Class: SDL_app (SDL window).
//NOTE: needs the Vulkan SDK headers + vulkan-1.lib ($(VKS) in the Makefile,
//NOTE: from the VULKAN_SDK environment variable) and SDL2 for the window and
//NOTE: surface; the loader itself (vulkan-1.dll) comes from System32 at run
//NOTE: time. vulkan.h must come first: SDL_vulkan.h then skips its own
//NOTE: VkInstance/VkSurfaceKHR typedefs (VULKAN_H_ guard).
#define SDL_MAIN_HANDLED
#include <windows.h>
#include <vulkan/vulkan.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static const int W = 640, H = 480;
static SDL_Window *g_win;
static VkInstance g_inst;
static VkSurfaceKHR g_surface;
static VkPhysicalDevice g_pdev;
static VkDevice g_dev;
static VkQueue g_queue;
static uint32_t g_qfamily;
static int g_have_q;
static VkSwapchainKHR g_swap;
static VkRenderPass g_pass;
static VkFormat g_fmt;
static VkExtent2D g_extent;
static uint32_t g_nimg;
static VkImage *g_imgs;
static VkImageView *g_views;
static VkFramebuffer *g_fbs;
static VkCommandPool g_pool;
static VkCommandBuffer *g_cmds;
static VkSemaphore g_acq_sem, g_pres_sem;
static double g_t;

static void
hsv (double h, float *r, float *g, float *b)
{
	int i = (int) (h * 6) % 6;
	double f = h * 6 - floor (h * 6);
	double q = 1 - f, t = f;
	switch (i) {
	case 0: *r = 1; *g = t; *b = 0; break;
	case 1: *r = q; *g = 1; *b = 0; break;
	case 2: *r = 0; *g = 1; *b = t; break;
	case 3: *r = 0; *g = q; *b = 1; break;
	case 4: *r = t; *g = 0; *b = 1; break;
	default: *r = 1; *g = 0; *b = q; break;
	}
}

static void
fail (const char *what, VkResult r)
{
	fprintf (stderr, "wintest: vk: %s: %d\n", what, (int) r);
	exit (2);
}

//NOTE: tear down everything make_chain() builds, so the chain can be rebuilt
//NOTE: after a resize (VK_ERROR_OUT_OF_DATE_KHR) or at shutdown.
static void
destroy_chain (void)
{
	if (!g_dev)
		return;
	if (g_fbs) {
		for (uint32_t i = 0; i < g_nimg; i++)
			vkDestroyFramebuffer (g_dev, g_fbs[i], NULL);
		free (g_fbs);
		g_fbs = NULL;
	}
	if (g_views) {
		for (uint32_t i = 0; i < g_nimg; i++)
			vkDestroyImageView (g_dev, g_views[i], NULL);
		free (g_views);
		g_views = NULL;
	}
	if (g_pass) {
		vkDestroyRenderPass (g_dev, g_pass, NULL);
		g_pass = 0;
	}
	if (g_pool) {
		vkDestroyCommandPool (g_dev, g_pool, NULL);
		g_pool = 0;
	}
	if (g_swap) {
		vkDestroySwapchainKHR (g_dev, g_swap, NULL);
		g_swap = 0;
	}
	free (g_imgs);
	g_imgs = NULL;
	free (g_cmds);
	g_cmds = NULL;
	g_nimg = 0;
}

static void
make_chain (void)
{
	VkSurfaceCapabilitiesKHR caps;
	VkSurfaceFormatKHR *fmts = NULL;
	uint32_t nfmt = 0;
	VkPresentModeKHR *pms = NULL;
	uint32_t npms = 0;
	VkSwapchainCreateInfoKHR sci;
	VkAttachmentDescription ad;
	VkAttachmentReference aref;
	VkSubpassDescription sub;
	VkRenderPassCreateInfo rpci;
	VkImageViewCreateInfo ivci;
	VkFramebufferCreateInfo fbci;
	VkCommandPoolCreateInfo cpci;
	VkCommandBufferAllocateInfo cbai;
	VkResult r;

	vkGetPhysicalDeviceSurfaceCapabilitiesKHR (g_pdev, g_surface, &caps);
	//NOTE: two-pass queries: a fixed array would silently truncate on
	//NOTE: drivers offering more formats or modes.
	r = vkGetPhysicalDeviceSurfaceFormatsKHR (g_pdev, g_surface,
		&nfmt, NULL);
	if (r)
		fail ("surface format count", r);
	fmts = calloc (nfmt, sizeof (VkSurfaceFormatKHR));
	r = vkGetPhysicalDeviceSurfaceFormatsKHR (g_pdev, g_surface,
		&nfmt, fmts);
	if (r)
		fail ("surface formats", r);
	r = vkGetPhysicalDeviceSurfacePresentModesKHR (g_pdev, g_surface,
		&npms, NULL);
	if (r)
		fail ("present mode count", r);
	pms = calloc (npms ? npms : 1, sizeof (VkPresentModeKHR));
	r = vkGetPhysicalDeviceSurfacePresentModesKHR (g_pdev, g_surface,
		&npms, pms);
	if (r)
		fail ("present modes", r);

	//NOTE: prefer the first BGRA/RGBA unorm format the surface offers;
	//NOTE: the list always contains at least one.
	g_fmt = fmts[0].format;
	for (uint32_t k = 0; k < nfmt; k++) {
		if (fmts[k].format == VK_FORMAT_B8G8R8A8_UNORM
		    || fmts[k].format == VK_FORMAT_R8G8B8A8_UNORM) {
			g_fmt = fmts[k].format;
			break;
		}
	}
	g_extent.width = caps.currentExtent.width;
	g_extent.height = caps.currentExtent.height;
	if (g_extent.width == 0xFFFFFFFFu) {
		int dw, dh;
		SDL_Vulkan_GetDrawableSize (g_win, &dw, &dh);
		g_extent.width = (uint32_t) dw;
		g_extent.height = (uint32_t) dh;
	}

	ZeroMemory (&sci, sizeof sci);
	sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
	sci.surface = g_surface;
	sci.minImageCount = caps.minImageCount ? caps.minImageCount : 2;
	sci.imageFormat = g_fmt;
	sci.imageColorSpace = fmts[0].colorSpace;
	sci.imageExtent = g_extent;
	sci.imageArrayLayers = 1;
	sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
		| VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	sci.preTransform = caps.currentTransform;
	sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	for (uint32_t k = 0; k < npms; k++)
		if (pms[k] == VK_PRESENT_MODE_MAILBOX_KHR) {
			sci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
			break;
		}
	sci.clipped = VK_TRUE;
	r = vkCreateSwapchainKHR (g_dev, &sci, NULL, &g_swap);
	if (r)
		fail ("create swapchain", r);
	r = vkGetSwapchainImagesKHR (g_dev, g_swap, &g_nimg, NULL);
	if (r)
		fail ("swapchain image count", r);
	g_imgs = calloc (g_nimg, sizeof (VkImage));
	r = vkGetSwapchainImagesKHR (g_dev, g_swap, &g_nimg, g_imgs);
	if (r)
		fail ("swapchain images", r);

	//NOTE: one render pass: single color attachment, cleared to the
	//NOTE: animated hue, stored, presented.
	ZeroMemory (&ad, sizeof ad);
	ad.format = g_fmt;
	ad.samples = VK_SAMPLE_COUNT_1_BIT;
	ad.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	ad.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	ad.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	ZeroMemory (&aref, sizeof aref);
	aref.attachment = 0;
	aref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ZeroMemory (&sub, sizeof sub);
	sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub.colorAttachmentCount = 1;
	sub.pColorAttachments = &aref;
	ZeroMemory (&rpci, sizeof rpci);
	rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
	rpci.attachmentCount = 1;
	rpci.pAttachments = &ad;
	rpci.subpassCount = 1;
	rpci.pSubpasses = &sub;
	r = vkCreateRenderPass (g_dev, &rpci, NULL, &g_pass);
	if (r)
		fail ("render pass", r);

	g_views = calloc (g_nimg, sizeof (VkImageView));
	g_fbs = calloc (g_nimg, sizeof (VkFramebuffer));
	ZeroMemory (&ivci, sizeof ivci);
	ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	ivci.format = g_fmt;
	ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ivci.subresourceRange.levelCount = 1;
	ivci.subresourceRange.layerCount = 1;
	ZeroMemory (&fbci, sizeof fbci);
	fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
	fbci.renderPass = g_pass;
	fbci.attachmentCount = 1;
	fbci.width = g_extent.width;
	fbci.height = g_extent.height;
	fbci.layers = 1;
	for (uint32_t i = 0; i < g_nimg; i++) {
		ivci.image = g_imgs[i];
		r = vkCreateImageView (g_dev, &ivci, NULL, &g_views[i]);
		if (r)
			fail ("image view", r);
		fbci.pAttachments = &g_views[i];
		r = vkCreateFramebuffer (g_dev, &fbci, NULL, &g_fbs[i]);
		if (r)
			fail ("framebuffer", r);
	}

	ZeroMemory (&cpci, sizeof cpci);
	cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	cpci.queueFamilyIndex = g_qfamily;
	r = vkCreateCommandPool (g_dev, &cpci, NULL, &g_pool);
	if (r)
		fail ("command pool", r);
	g_cmds = calloc (g_nimg, sizeof (VkCommandBuffer));
	ZeroMemory (&cbai, sizeof cbai);
	cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	cbai.commandPool = g_pool;
	cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	cbai.commandBufferCount = g_nimg;
	r = vkAllocateCommandBuffers (g_dev, &cbai, g_cmds);
	if (r)
		fail ("allocate command buffers", r);
	free (fmts);
	free (pms);
}

static void
draw (uint32_t img)
{
	VkCommandBufferBeginInfo cbhi;
	VkRenderPassBeginInfo rpbi;
	VkClearValue cv;
	VkRect2D area;
	float r, g, b;

	hsv (fmod (g_t * 0.15, 1.0), &r, &g, &b);
	cv.color.float32[0] = r;
	cv.color.float32[1] = g;
	cv.color.float32[2] = b;
	cv.color.float32[3] = 1.0f;

	vkResetCommandBuffer (g_cmds[img], 0);
	ZeroMemory (&cbhi, sizeof cbhi);
	cbhi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	cbhi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (vkBeginCommandBuffer (g_cmds[img], &cbhi))
		return;
	ZeroMemory (&rpbi, sizeof rpbi);
	rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	rpbi.renderPass = g_pass;
	rpbi.framebuffer = g_fbs[img];
	area.offset.x = 0;
	area.offset.y = 0;
	area.extent = g_extent;
	rpbi.renderArea = area;
	rpbi.clearValueCount = 1;
	rpbi.pClearValues = &cv;
	vkCmdBeginRenderPass (g_cmds[img], &rpbi,
		VK_SUBPASS_CONTENTS_INLINE);
	vkCmdEndRenderPass (g_cmds[img]);
	vkEndCommandBuffer (g_cmds[img]);
	g_t += 0.016;
}

static void
present_frame (uint32_t img)
{
	VkSubmitInfo si;
	VkPresentInfoKHR pi;
	VkPipelineStageFlags stage =
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkResult r;

	ZeroMemory (&si, sizeof si);
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.waitSemaphoreCount = 1;
	si.pWaitSemaphores = &g_acq_sem;
	si.pWaitDstStageMask = &stage;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &g_cmds[img];
	si.signalSemaphoreCount = 1;
	si.pSignalSemaphores = &g_pres_sem;
	r = vkQueueSubmit (g_queue, 1, &si, VK_NULL_HANDLE);
	if (r) {
		fprintf (stderr, "wintest: vk: submit: %d\n", (int) r);
		return;
	}
	ZeroMemory (&pi, sizeof pi);
	pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
	pi.waitSemaphoreCount = 1;
	pi.pWaitSemaphores = &g_pres_sem;
	pi.swapchainCount = 1;
	pi.pSwapchains = &g_swap;
	pi.pImageIndices = &img;
	r = vkQueuePresentKHR (g_queue, &pi);
	if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
		destroy_chain ();
		make_chain ();
	} else if (r)
		fprintf (stderr, "wintest: vk: present: %d\n", (int) r);
}

int
main (int argc, char **argv)
{
	VkApplicationInfo app;
	VkInstanceCreateInfo ici;
	VkDeviceQueueCreateInfo dqci;
	VkDeviceCreateInfo dci;
	VkPhysicalDeviceFeatures feats;
	VkPhysicalDeviceProperties props;
	VkSemaphoreCreateInfo semi;
	VkPhysicalDevice *pdevs = NULL;
	uint32_t npdev = 0;
	VkResult r;
	const char **exts = NULL;
	uint32_t nexts = 0;
	SDL_Event ev;
	float prio = 1.0f;

	if (SDL_Init (SDL_INIT_VIDEO)) {
		fprintf (stderr, "wintest: vk: SDL_Init: %s\n",
			SDL_GetError ());
		return 1;
	}
	g_win = SDL_CreateWindow ("gfx - vulkan", SDL_WINDOWPOS_CENTERED,
		SDL_WINDOWPOS_CENTERED, W, H,
		SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
	if (!g_win) {
		fprintf (stderr, "wintest: vk: window: %s\n", SDL_GetError ());
		return 1;
	}
	SDL_Vulkan_GetInstanceExtensions (g_win, &nexts, NULL);
	exts = calloc (nexts, sizeof (char *));
	SDL_Vulkan_GetInstanceExtensions (g_win, &nexts, exts);

	ZeroMemory (&app, sizeof app);
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "vk";
	app.apiVersion = VK_API_VERSION_1_0;
	ZeroMemory (&ici, sizeof ici);
	ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ici.pApplicationInfo = &app;
	ici.enabledExtensionCount = nexts;
	ici.ppEnabledExtensionNames = exts;
	r = vkCreateInstance (&ici, NULL, &g_inst);
	if (r)
		fail ("create instance", r);
	{
		SDL_bool ok = SDL_Vulkan_CreateSurface (g_win, g_inst,
			&g_surface);
		if (!ok) {
			fprintf (stderr, "wintest: vk: surface: %s\n",
				SDL_GetError ());
			return 1;
		}
	}

	//NOTE: pick the first physical device with a queue family that does
	//NOTE: both graphics and presentation; g_qfamily is only meaningful
	//NOTE: once g_have_q is set (family 0 is a legal value).
	r = vkEnumeratePhysicalDevices (g_inst, &npdev, NULL);
	if (r)
		fail ("device count", r);
	pdevs = calloc (npdev, sizeof (VkPhysicalDevice));
	r = vkEnumeratePhysicalDevices (g_inst, &npdev, pdevs);
	if (r)
		fail ("enumerate devices", r);
	for (uint32_t i = 0; i < npdev && !g_have_q; i++) {
		uint32_t nq = 16;
		VkQueueFamilyProperties qfps[16];
		vkGetPhysicalDeviceQueueFamilyProperties (pdevs[i], &nq, qfps);
		for (uint32_t k = 0; k < nq; k++) {
			VkBool32 ok = VK_FALSE;
			vkGetPhysicalDeviceSurfaceSupportKHR (pdevs[i], k,
				g_surface, &ok);
			if ((qfps[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) && ok) {
				g_pdev = pdevs[i];
				g_qfamily = k;
				g_have_q = 1;
				break;
			}
		}
	}
	if (!g_have_q) {
		fprintf (stderr,
			"wintest: vk: no graphics+present queue family\n");
		return 1;
	}
	vkGetPhysicalDeviceProperties (g_pdev, &props);
	printf ("wintest: vk: device: %s (api %u.%u.%u)\n", props.deviceName,
		VK_VERSION_MAJOR (props.apiVersion),
		VK_VERSION_MINOR (props.apiVersion),
		VK_VERSION_PATCH (props.apiVersion));
	ZeroMemory (&feats, sizeof feats);

	ZeroMemory (&dqci, sizeof dqci);
	dqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	dqci.queueFamilyIndex = g_qfamily;
	dqci.queueCount = 1;
	dqci.pQueuePriorities = &prio;
	ZeroMemory (&dci, sizeof dci);
	dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &dqci;
	dci.pEnabledFeatures = &feats;
	//NOTE: VK_KHR_swapchain is a device extension: it must be enabled
	//NOTE: here, or vkCreateSwapchainKHR dispatches through a NULL
	//NOTE: pointer (the loader reports "Driver's function pointer was
	//NOTE: NULL"). The instance extensions above only cover the surface.
	{
		static const char *dev_exts[] = {
			VK_KHR_SWAPCHAIN_EXTENSION_NAME };
		dci.enabledExtensionCount = 1;
		dci.ppEnabledExtensionNames = dev_exts;
	}
	r = vkCreateDevice (g_pdev, &dci, NULL, &g_dev);
	if (r)
		fail ("create device", r);
	vkGetDeviceQueue (g_dev, g_qfamily, 0, &g_queue);

	ZeroMemory (&semi, sizeof semi);
	semi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
	r = vkCreateSemaphore (g_dev, &semi, NULL, &g_acq_sem);
	if (r)
		fail ("acquire semaphore", r);
	r = vkCreateSemaphore (g_dev, &semi, NULL, &g_pres_sem);
	if (r)
		fail ("present semaphore", r);

	make_chain ();
	printf ("wintest: vk: running (%u images, %ux%u, fmt %u)\n", g_nimg,
		g_extent.width, g_extent.height, (unsigned) g_fmt);

	while (1) {
		uint32_t img = 0;
		while (SDL_PollEvent (&ev)) {
			if (ev.type == SDL_QUIT)
				goto done;
		}
		r = vkAcquireNextImageKHR (g_dev, g_swap, UINT64_MAX,
			g_acq_sem, VK_NULL_HANDLE, &img);
		if (r == VK_ERROR_OUT_OF_DATE_KHR) {
			destroy_chain ();
			make_chain ();
			Sleep (16);
			continue;
		}
		if (r) {
			fprintf (stderr, "wintest: vk: acquire: %d\n",
				(int) r);
			Sleep (50);
			continue;
		}
		draw (img);
		present_frame (img);
		Sleep (16);
	}
done:
	destroy_chain ();
	vkDeviceWaitIdle (g_dev);
	vkDestroySemaphore (g_dev, g_acq_sem, NULL);
	vkDestroySemaphore (g_dev, g_pres_sem, NULL);
	vkDestroyDevice (g_dev, NULL);
	vkDestroySurfaceKHR (g_inst, g_surface, NULL);
	vkDestroyInstance (g_inst, NULL);
	free (pdevs);
	free (exts);
	SDL_DestroyWindow (g_win);
	SDL_Quit ();
	(void) argc;
	(void) argv;
	return 0;
}
