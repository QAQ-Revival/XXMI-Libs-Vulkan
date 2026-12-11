#include "PresentPass.h"

#include <time.h>
#include <algorithm>

#include "../ResourceLoading.h"
#include "Bridge.h"
#include "DeviceRemoved.h"
#include "DrawPath.h"
#include "Dx12CommandQueue.h"
#include "Dx12Device.h"
#include "Dx12SwapChain.h"
#include "FrameBoundary.h"
#include "FrameDump.h"
#include "PresentTimeline.h"
#include "ShimContext.h"
#include "ShimObjects.h"

#include "util.h"

#include "../CommandList.h"
#include "../globals.h"
#include "../HackerContext.h"
#include "../HackerDevice.h"
#include "../Hunting.h"
#include "../IniHandler.h"
#include "../input.h"
#include "../Overlay.h"
#include "../Override.h"
#include "../vk/VkDrawPath.h"
#include "../vk/VkScope.h"
#include "../desktop/Channel.h"

// Frame actions are run for one swap chain at a time, the first one that
// presents. Another only gets its turn when that one is gone.
static Dx12SwapChain *presenting;
static bool resolution_known;
static PresentTimeline timeline;
static uint64_t last_frame_ticks;
static uint64_t present_serial;
static uint64_t pending_present;
static bool pending_post;
static bool pending_interrupted;
static UINT phase_buffer = UINT_MAX;
// While the boundary pass runs, which has no buffer of the swap chain to use
static bool boundary_commands;
// See Dx12ShimNoPicture
static bool no_picture;
static void invalidate_replay();
static void invalidate_snapshot();
// Mods that draw to the screen from [Present] count on the viewport the game
// left behind, which with D3D11 covers the back buffer by then. Here the game
// leaves nothing behind, so every frame starts out with this.
static D3D11_VIEWPORT viewport;

// Wrappers of the swap chain's buffers by index. The engine may hold on to
// them and to views of them for as long as it likes, so they do not keep the
// buffers alive: the game could never resize its swap chain otherwise. When
// the buffers go, the wrappers are left without a resource.
static ShimTexture2D *back_buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
static ID3D12Resource *suspended_buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];

ID3D11Resource* Dx12ShimBackBuffer()
{
	ID3D12Resource *buffer;
	UINT index;

	// Every swap chain that can present for D3D12 is an IDXGISwapChain3
	if (boundary_commands || !presenting || presenting->mVersion < 3 || presenting->Resizing())
		return NULL;

	index = phase_buffer != UINT_MAX ? phase_buffer : presenting->mOrig->GetCurrentBackBufferIndex();
	if (index >= ARRAYSIZE(back_buffers))
		return NULL;
	ID3D12CommandQueue *queue = presenting->PresentQueue(index);
	if (!queue || queue != dx12_shim->queue)
		return NULL;

	if (!back_buffers[index]) {
		if (FAILED(presenting->mOrig->GetBuffer(index, IID_PPV_ARGS(&buffer))))
			return NULL;
		// Between frames is the only time we record anything that
		// can use it, and then it is in the state to be presented in
		back_buffers[index] = ShimWrapTexture2D(buffer, D3D12_RESOURCE_STATE_PRESENT);
		back_buffers[index]->r.present_queue = queue;
		buffer->Release();
	}

	back_buffers[index]->AddRef();
	return back_buffers[index];
}

bool Dx12ShimNoPicture()
{
	return no_picture;
}

bool Dx12ShimPresentBufferUsable(const ShimResource *resource)
{
	return phase_buffer < ARRAYSIZE(back_buffers) && !boundary_commands
		&& back_buffers[phase_buffer] && &back_buffers[phase_buffer]->r == resource;
}

static bool needs_present_state(const ShimTexture2D *buffer)
{
	return buffer && buffer->r.resource
		&& (buffer->r.state != D3D12_RESOURCE_STATE_PRESENT || !buffer->r.subresource_states.empty());
}

static void restore_present_state()
{
	for (ShimTexture2D *buffer : back_buffers) {
		if (needs_present_state(buffer))
			Dx12ShimSetState(&buffer->r, D3D12_RESOURCE_STATE_PRESENT);
	}
}

static void submit()
{
	restore_present_state();
	Dx12ShimSubmit();
	Dx12LogDebugMessages();
}

HRESULT Dx12SwapChainBuffersIdle(Dx12SwapChain *swap_chain)
{
	Dx12ShimLock();
	HRESULT hr = S_OK;
	if (swap_chain == presenting) {
		restore_present_state();
		hr = Dx12ShimSubmitAndWait();
		Dx12LogDebugMessages();
	}
	Dx12ShimUnlock();
	return hr;
}

void Dx12SwapChainBuffersSuspended(Dx12SwapChain *swap_chain)
{
	if (swap_chain != presenting)
		return;
	for (UINT i = 0; i < ARRAYSIZE(back_buffers); i++) {
		if (auto *buffer = back_buffers[i]) {
			suspended_buffers[i] = buffer->r.resource;
			buffer->r.resource = nullptr;
			buffer->r.touched_epoch = 0;
		}
	}
}

static void discard_back_buffers(Dx12SwapChain *swap_chain, bool restore)
{
	for (UINT i = 0; i < ARRAYSIZE(back_buffers); i++) {
		ShimTexture2D *&buffer = back_buffers[i];
		ID3D12Resource *previous = suspended_buffers[i];
		suspended_buffers[i] = nullptr;
		if (!buffer)
			continue;
		// Existing views can be used again only if DXGI kept the same buffer.
		ID3D12Resource *current;
		if (restore && previous && SUCCEEDED(swap_chain->mOrig->GetBuffer(i, IID_PPV_ARGS(&current)))) {
			if (current == previous)
				buffer->r.resource = current;
			current->Release();
			if (buffer->r.resource)
				continue;
		}
		buffer->r.resource = NULL;
		buffer->r.present_queue = nullptr;
		buffer->Release();
		buffer = NULL;
	}
}

void Dx12SwapChainBuffersResized(Dx12SwapChain *swap_chain, HRESULT hr)
{
	if (swap_chain != presenting)
		return;
	discard_back_buffers(swap_chain, FAILED(hr) && SUCCEEDED(swap_chain->mQueue->mDevice->mOrig->GetDeviceRemovedReason()));
	if (SUCCEEDED(hr)) {
		resolution_known = false;
		pending_present = 0;
		invalidate_replay();
		invalidate_snapshot();
	}
}

void Dx12SwapChainBuffersReleased(Dx12SwapChain *swap_chain)
{
	Dx12ShimLock();
	if (swap_chain == presenting) {
		discard_back_buffers(swap_chain, false);
		resolution_known = false;
		timeline = {};
		last_frame_ticks = 0;
		pending_present = 0;
		invalidate_replay();
		invalidate_snapshot();
		presenting = NULL;
	}
	Dx12ShimUnlock();
}

static bool select_present_buffer(Dx12SwapChain *swap_chain)
{
	if (swap_chain->mVersion < 3 || swap_chain->Resizing())
		return false;
	const UINT index = swap_chain->mOrig->GetCurrentBackBufferIndex();
	ID3D12CommandQueue *queue = swap_chain->PresentQueue(index);
	if (!queue)
		return false;
	if (!dx12_shim) {
		// Why not is noted where it fails
		if (!Dx12ShimCreate(swap_chain->mQueue->mDevice, swap_chain->mQueue, swap_chain->mHardwareAdapter))
			return false;
		Dx12EventNote("The engine is set up on the D3D12 device, at present %llu of its swap chain", present_serial + 1);
	}
	if (swap_chain->mQueue->mDevice->mOrig != dx12_shim->device || !Dx12ShimSetQueue(queue))
		return false;
	phase_buffer = index;
	return true;
}

static bool begin(Dx12SwapChain *swap_chain)
{
	DXGI_SWAP_CHAIN_DESC desc;

	if ((presenting && swap_chain != presenting) || swap_chain->mQueue->mOrig->GetDesc().NodeMask > 1
	    || !select_present_buffer(swap_chain))
		return false;
	// Frame generation middleware may load nvapi64.dll after the device was
	// made and the first present
	if (!presenting || !(present_serial & 255))
		Dx12HookLatencyMarkers(0);
	presenting = swap_chain;

	if (!resolution_known && SUCCEEDED(swap_chain->mOrig->GetDesc(&desc))) {
		resolution_known = true;
		viewport = { 0, 0, (float)desc.BufferDesc.Width, (float)desc.BufferDesc.Height, D3D11_MIN_DEPTH, D3D11_MAX_DEPTH };
		if (G->mResolutionInfo.from == GetResolutionFrom::SWAP_CHAIN) {
			G->mResolutionInfo.width = desc.BufferDesc.Width;
			G->mResolutionInfo.height = desc.BufferDesc.Height;
			Dx12LogInfo("Got resolution from swap chain: %ix%i\n", G->mResolutionInfo.width, G->mResolutionInfo.height);
		}
	}
	return true;
}

// The engine's overlay, drawing through the shim to the buffer about to be
// presented. Only made once there is something to show.
static Overlay *overlay;

bool Dx12DrawOverlay()
{
	static ULONGLONG retry_at;

	// Within a draw of the game what the context draws goes to the game's
	// list with the game's pipeline, which the overlay's shaders are not for
	if (!dx12_shim || Dx12InDrawScope() || !OverlayHasAnythingToDraw())
		return false;

	if (!overlay) {
		// Not every frame: what failed may take a while to pass
		if (GetTickCount64() < retry_at)
			return false;
		try {
			overlay = new Overlay(dx12_shim->hacker_device, dx12_shim->hacker_context, NULL);
		} catch (...) {
			Dx12LogInfo("*** Failed to create the overlay, trying again in a while\n");
			retry_at = GetTickCount64() + 5000;
			return false;
		}
	}
	return overlay->DrawOverlay();
}

// The presents frame generation adds repeat the [Present] of the game's frame
// as it ran: the variables it wrote, pre and post, are given back what they
// held before it, the pools it touched their slots, and the ini params what
// it saw. Whatever a repeat writes to variables, ini params and the slots of
// pools is undone after.
static VariableWriteLog frame_writes;
static PoolUndoLog frame_pools;
static std::vector<DirectX::XMFLOAT4> params_seen;
static CommandListFrame pre_frame, post_frame;
static bool present_seen_valid;
// Post of this present is still to go to frame_writes
static bool frame_writes_open;

// Whether [Present] and its post for the game's frame left the swap chain's
// buffers alone. Then running them again for a repeat would only do again to
// the same resources what they did, with nothing of it on the picture being
// presented, and the repeat leaves them out.
static bool present_left_buffers;

static void invalidate_replay()
{
	present_seen_valid = false;
	frame_writes_open = false;
	frame_writes.clear();
	frame_pools.clear();
	params_seen.clear();
}

static void upload_params()
{
	ID3D11Texture1D *texture = dx12_shim->hacker_device->mIniTexture;
	ID3D11DeviceContext1 *context = dx12_shim->hacker_context->GetPassThroughOrigContext1();
	D3D11_MAPPED_SUBRESOURCE mapped;

	if (texture && SUCCEEDED(context->Map(texture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
		memcpy(mapped.pData, G->iniParams.data(), sizeof(DirectX::XMFLOAT4) * G->iniParams.size());
		context->Unmap(texture, 0);
	}
}

// Command lists only upload the params when they change them
static void set_params(const std::vector<DirectX::XMFLOAT4> &params)
{
	size_t bytes = sizeof(DirectX::XMFLOAT4) * params.size();

	if (memcmp(G->iniParams.data(), params.data(), bytes)) {
		memcpy(G->iniParams.data(), params.data(), bytes);
		upload_params();
	}
}

// Whether a command list that ran since submit() used a buffer of the swap
// chain: those are in the state to be presented in until then
static bool back_buffer_used()
{
	for (ShimTexture2D *buffer : back_buffers) {
		if (needs_present_state(buffer))
			return true;
	}
	return false;
}

static CommandListFrame command_list_frame()
{
	return {G->frame_no, G->gTime.load(std::memory_order_relaxed), G->gFrameTime};
}

// What [Present] reads of the game's frame, taken at its boundary: the values
// of all variables and of the local variables of [Present], the ini params,
// and the slots of pools and what custom resources refer to as they were
// before the boundary pass first changed them. Pools and custom resources
// that only the presentation pass changes are as they are.
struct BoundarySnapshot {
	uint64_t number = 0;
	unsigned generation = 0;
	std::vector<std::pair<float*, float>> values;
	std::vector<DirectX::XMFLOAT4> params;
	PoolUndoLog pools;
	CustomResourceUndoLog resources;
	CommandListFrame pre{}, post{};
	// The variables the input of the boundary wrote, between [Present] and
	// its post commands, in the order of their addresses
	std::vector<float*> input_written;
	bool presented = false;
	bool left_buffers = false;
	// The commands the boundary pass left for the presentation pass
	unsigned left = 0;
	// A present has come since, whatever was run for it
	bool awaited = false;
};
static BoundarySnapshot snapshot;
int dx12_present_fault;
// Moved on with each time the configuration is read, which makes new
// variables, pools and command lists
static unsigned config_generation = 1;
static unsigned presentation_generation;
static bool present_has_presentation;
static unsigned locals_generation;
static std::vector<float*> present_locals;
// For CommandListFrame::limit_frame, apart from any FRAME_NUMBER
static unsigned presentation_serial = 0x80000000u;

// The last frame of the game that a source other than the DXGI presents
// reported, see FrameBoundary.h
static RenderFrameStamp boundary_stamp;
static uint64_t marker_ticks;
static uint64_t marker_id;
static FrameBoundarySource marker_source;
static bool marker_seen;
static bool boundary_deferred;
static uint64_t last_boundary_ticks;
// An input event at a boundary, for the timeout of hunting at the next present
static bool boundary_input_event;

// With dx12_note_written_variables, in place of the global variables in
// snapshot.values: what each write of a variable since the boundary found the
// variable to hold (CommandList.h variable_boundary_log), the latest last, so
// that going back through them leaves each variable as the first write found
// it. The local variables of [Present] are few and stay in snapshot.values.
static VariableWriteLog since_boundary;
// Every so many boundaries all the global variables are noted as well, and
// compared with what since_boundary put back at the first picture of the
// frame: a write that is not noted would go unseen otherwise.
const unsigned VERIFY_EVERY = 256;
static unsigned verify_countdown = VERIFY_EVERY / 8;
static std::vector<std::pair<float*, float>> verify_values;

// For as long as there is no frame whose boundary the writes are noted from
static void stop_noting_writes()
{
	variable_boundary_log = NULL;
	variable_boundary_log_overflowed = false;
	since_boundary.clear();
	verify_values.clear();
}

static void invalidate_snapshot()
{
	snapshot.number = 0;
	stop_noting_writes();
	snapshot.values.clear();
	snapshot.input_written.clear();
	snapshot.pools.clear();
	ReleaseCustomResourceStates(snapshot.resources);
}

// A present is of the frame the last boundary ended while that boundary is
// recent: a game that stops reporting its frames, as some do in a menu, has
// [Present] run by the presents again. The first present after a boundary is
// of its frame however long it took to come, though. The boundary pass has
// written the variables of the frame by then and left the rest of [Present]
// to that present: a mod that puts a texture together once and clears the
// variable that asks for it would be left with the variable cleared and no
// texture, were the present taken for one with no frame to it. It comes late
// when the boundary pass itself takes long, loading what a character that
// has just come into view computes with, or when the thread recording the
// next frame keeps the lock for as long, loading what its draws need.
static RenderFrameStamp external_boundary(uint64_t ticks)
{
	if (!boundary_stamp.number)
		return {};
	if (PresentTimeline::IsRecent(ticks, boundary_stamp.ticks))
		return boundary_stamp;
	if (snapshot.number == boundary_stamp.number && snapshot.awaited && dx12_present_fault != 2) {
		static unsigned noted;

		dx12_perf.pictures_late++;
		if (noted < 20) {
			noted++;
			Dx12EventNote("The first picture after the end of the game's frame %u came %llu ms after it: [Present] is run "
				"for it as for one that comes at once (%llu such pictures so far, the first 20 are noted)",
				snapshot.pre.number, (ticks - boundary_stamp.ticks) / 1000, dx12_perf.pictures_late);
		}
		return boundary_stamp;
	}
	return {};
}

static bool presentation_needed()
{
	if (presentation_generation != config_generation) {
		presentation_generation = config_generation;
		const CommandListCommand *first = nullptr;
		present_has_presentation = !CommandListIsFrameStateOnly(&G->present_command_list, &first)
			|| !CommandListIsFrameStateOnly(&G->post_present_command_list, &first);
		if (first)
			Dx12LogInfo("[Present] has commands that only run for the pictures presented, the first: %S\n", first->ini_line.c_str());
		else
			Dx12LogInfo("[Present] has no commands that only run for the pictures presented\n");
	}
	return present_has_presentation;
}

static bool frame_input_actions(HackerDevice *device)
{
	bool new_event;

	Dx12FrameDumpAdvanceCaptureWindow();

	if (G->hunting == HUNTING_MODE_ENABLED)
		UpdateHuntingBufferSelection(device);

	CriticalSectionGuard(&G->mCriticalSection);
	new_event = DispatchInputEvents(device);

	CurrentTransition.UpdatePresets(device);
	CurrentTransition.UpdateTransitions(device);
	return new_event;
}

static void take_snapshot()
{
	if (locals_generation != config_generation) {
		locals_generation = config_generation;
		present_locals.clear();
		CommandListCollectLocalVariables(&G->present_command_list, present_locals);
		CommandListCollectLocalVariables(&G->post_present_command_list, present_locals);
	}
	// For vk_perf.txt
	UINT64 part = __rdtsc(), now;
	const auto part_over = [&](int which) {
		now = __rdtsc();
		dx12_perf.snapshot[which] += now - part;
		part = now;
	};

	dx12_perf.snapshot_globals = command_list_global_values.size();
	dx12_perf.snapshot_locals = present_locals.size();
	dx12_perf.snapshot_params = G->iniParams.size();
	dx12_perf.snapshot_pools = snapshot.pools.size();
	dx12_perf.snapshot_resources = snapshot.resources.size();
	snapshot.values.clear();
	// Mods with menus of many options declare thousands of global variables
	// each: a hundred and fifty thousand have been seen in one configuration
	dx12_perf.written_noted += since_boundary.size();
	dx12_perf.written_overflowed += variable_boundary_log_overflowed;
	stop_noting_writes();
	if (G->dx12_note_written_variables) {
		variable_boundary_log = &since_boundary;
		if (!--verify_countdown) {
			verify_countdown = VERIFY_EVERY;
			verify_values.reserve(command_list_global_values.size());
			for (float *variable : command_list_global_values)
				verify_values.emplace_back(variable, *variable);
		}
	} else {
		snapshot.values.reserve(command_list_global_values.size() + present_locals.size());
		for (float *variable : command_list_global_values)
			snapshot.values.emplace_back(variable, *variable);
	}
	part_over(0);
	for (float *variable : present_locals)
		snapshot.values.emplace_back(variable, *variable);
	part_over(1);
	snapshot.params = G->iniParams;
	part_over(2);
	snapshot.input_written.clear();
	snapshot.pools.clear();
	ReleaseCustomResourceStates(snapshot.resources);
	part_over(3);
	snapshot.pre = command_list_frame();
	snapshot.number = boundary_stamp.number;
	snapshot.generation = config_generation;
	snapshot.presented = false;
	snapshot.left_buffers = false;
	snapshot.left = 0;
	snapshot.awaited = true;
}

// The keys, presets and transitions of the game's frame, where a present of
// D3D11 has them: after [Present] and before its post commands, which
// evaluate their conditions again. A mod counts on that order where a key
// starts a countdown that post takes one off: an option of which only one of
// a group can be chosen is marked by the key, the others of the group are
// cleared by the [Present] that finds the countdown at one, and only then is
// the mark taken off. With the keys before [Present] the mark is taken off
// first, and the choice is cleared with the others one frame later.
static void boundary_input()
{
	static VariableWriteLog writes;

	writes.clear();
	variable_write_log = &writes;
	// What a key runs is not a command of the boundary pass
	boundary_commands = false;
	command_list_trace_run = "the keys, presets and transitions at the frame boundary";
	boundary_input_event |= frame_input_actions(dx12_shim->hacker_device);
	command_list_trace_run = NULL;
	boundary_commands = true;
	variable_write_log = NULL;

	for (const auto &write : writes)
		snapshot.input_written.push_back(write.first);
	std::sort(snapshot.input_written.begin(), snapshot.input_written.end());
	snapshot.input_written.erase(std::unique(snapshot.input_written.begin(), snapshot.input_written.end()),
		snapshot.input_written.end());
	dx12_perf.input_written += snapshot.input_written.size();
}

static void presentation_pass(bool picture);

// Before the boundary of the next frame takes the place of the last: a frame
// that no picture was presented of still has the commands its boundary pass
// left for one. They are run now, without a buffer of the swap chain, as
// they would have been for a picture: the boundary pass has written the
// variables as if they had run, and nothing runs them later.
static void settle_frame()
{
	static unsigned noted;

	if (!snapshot.number || snapshot.presented || !snapshot.left || dx12_present_fault == 2)
		return;
	dx12_perf.pictures_none++;
	if (noted < 20) {
		noted++;
		// Of the boundary pass that noted the snapshot, the last to run
		const wchar_t *line = CommandListBoundaryPassLeftFirst();
		char first[400];
		const int length = WideCharToMultiByte(CP_UTF8, 0, line, (int)min(wcslen(line), (size_t)120), first, sizeof(first) - 1, NULL, NULL);

		first[max(length, 0)] = 0;
		Dx12EventNote("The game's frame %u had no picture presented when the next ended: the %u commands [Present] had left "
			"for one are run without, the first of them %s (%llu such frames so far, the first 20 are noted)",
			snapshot.pre.number, snapshot.left, first, dx12_perf.pictures_none);
	}
	presentation_pass(false);
}

// The end of a frame of the game, apart from the presents: what [Present]
// does to variables, ini params, pools and references happens here, once per
// frame and before the game records the next one. The commands that do more
// wait for the presentation pass.
static void boundary_pass(uint64_t ticks)
{
	const bool by_submission = VkModsCountsFrames();

	boundary_deferred = false;
	if (!by_submission && last_boundary_ticks)
		G->gFrameTime = (ticks - last_boundary_ticks) / 1'000'000.0f;
	last_boundary_ticks = ticks;
	G->gTime.store((ticks - G->ticks_at_launch) / 1'000'000.0f, std::memory_order_relaxed);

	if (!dx12_shim || !presenting || presenting->Resizing()) {
		if (!by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
		snapshot.number = 0;
		stop_noting_writes();
		return;
	}
	Profiling::Spike::Scope spike(Profiling::Spike::COMMAND_LIST, L"[Present] at the frame boundary");
	Dx12PerfScope perf(DX12_PERF_BOUNDARY);
	// For the lines of a game that stops presenting: which part it is in
	Dx12ShimDoing doing("noting the variables at a frame boundary");

	// For vk_perf.txt: the time stamp counter as each part is over
	UINT64 part = __rdtsc(), now;
	const auto part_over = [&](Dx12PerfBoundary which) {
		now = __rdtsc();
		dx12_perf.boundary[which] += now - part;
		part = now;
	};

	if (G->gConfigInitialized && !dx12_mods_disabled) {
		doing.Now("running [Present] for a frame that had no picture");
		settle_frame();
		part_over(DX12_PERF_BOUNDARY_REST);
		doing.Now("noting the variables at a frame boundary");
		take_snapshot();
		part_over(DX12_PERF_BOUNDARY_SNAPSHOT);
		CommandListBoundaryPassBegins();
		boundary_commands = true;
		pool_undo_epoch++;
		pool_undo_log = &snapshot.pools;
		custom_resource_undo_log = &snapshot.resources;
		doing.Now("running [Present] at a frame boundary");
		command_list_trace_run = "the boundary pass";
		RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->present_command_list, NULL, false,
			&snapshot.pre, CommandListPass::BOUNDARY);
		command_list_trace_run = NULL;
		part_over(DX12_PERF_BOUNDARY_PRESENT);
		PublishActivityChannel();
		part_over(DX12_PERF_BOUNDARY_ACTIVITY);
		doing.Now("running the keys, presets and transitions at a frame boundary");
		boundary_input();
		part_over(DX12_PERF_BOUNDARY_INPUT);
		if (!by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
		snapshot.post = command_list_frame();
		doing.Now("running the post commands of [Present] at a frame boundary");
		command_list_trace_run = "the boundary pass, the post commands";
		RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true,
			&snapshot.post, CommandListPass::BOUNDARY);
		command_list_trace_run = NULL;
		snapshot.left = CommandListBoundaryPassLeft();
		pool_undo_log = NULL;
		custom_resource_undo_log = NULL;
		boundary_commands = false;
		part_over(DX12_PERF_BOUNDARY_POST);
		doing.Now("ending the frame of the engine at a frame boundary");
	} else {
		doing.Now("running the keys, presets and transitions at a frame boundary");
		boundary_input_event |= frame_input_actions(dx12_shim->hacker_device);
		part_over(DX12_PERF_BOUNDARY_INPUT);
		snapshot.number = 0;
		stop_noting_writes();
		if (!by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
	}

	dx12_shim->hacker_context->ResetCallCounters();
	Dx12DrawPathFrameEnded();
	Dx12DrawPathEngineRan();
	part_over(DX12_PERF_BOUNDARY_REST);
}

void Dx12FrameBoundary(FrameBoundarySource source, uint64_t id)
{
	// A D3D11 game can make a D3D12 device before its first present, which
	// hooks the Reflex markers it then sets. HackerSwapChain::RunFrameActions
	// runs [Present] and counts its frames, so a boundary here would count
	// each frame twice.
	if (Dx12IsD3D11Game())
		return;

	const uint64_t ticks = GetSystemTicks();

	if (source != FrameBoundarySource::VULKAN_PRESENT) {
		if (marker_seen && source != marker_source && PresentTimeline::IsRecent(ticks, marker_ticks))
			return;
		if (marker_seen && source == marker_source && id == marker_id)
			return;
		if (!marker_seen || source != marker_source)
		{
			Dx12LogInfo("Frame boundaries from Reflex latency markers of the %s device\n",
				source == FrameBoundarySource::D3D_LATENCY_MARKER ? "D3D" : "Vulkan");
			Dx12EventNote("Frame boundaries are taken from the Reflex latency markers of the %s device",
				source == FrameBoundarySource::D3D_LATENCY_MARKER ? "D3D" : "Vulkan");
		}
		marker_seen = true;
		marker_source = source;
		marker_id = id;
		marker_ticks = ticks;
	} else if (marker_seen && PresentTimeline::IsRecent(ticks, marker_ticks)) {
		return;
	}

	boundary_stamp = {boundary_stamp.number + 1, ticks};
	// Our present ran [Present] for the frame before, and its post is
	// still to run in Dx12PresentEnd. A present of the presentation pass
	// has nothing left to run there, and the game may be recording its next
	// frame while that present waits in DXGI.
	if (pending_present && pending_post) {
		boundary_deferred = true;
		return;
	}
	boundary_pass(ticks);
}

static void run_deferred_boundary()
{
	if (boundary_deferred && !pending_present)
		boundary_pass(GetSystemTicks());
}

static void run_present_list_for_frame()
{
	frame_writes.clear();
	frame_pools.clear();
	pool_undo_epoch++;
	params_seen = G->iniParams;
	pre_frame = command_list_frame();
	variable_write_log = &frame_writes;
	pool_undo_log = &frame_pools;
	command_list_trace_run = "[Present] at a present, with no frame boundary known";
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->present_command_list, NULL, false);
	command_list_trace_run = NULL;
	PublishActivityChannel();
	variable_write_log = NULL;
	pool_undo_log = NULL;
	present_seen_valid = true;
	frame_writes_open = true;
	present_left_buffers = !back_buffer_used();
}

// A repeat leaves the variables, pools and ini params as the frame's post left
// them, the same as running [Present] again and undoing its writes
static void skip_present_list()
{
	static bool noted;

	InterlockedIncrement64(&dx12_stats.present_skips);
	if (!noted) {
		noted = true;
		Dx12LogInfo("Frame generation presents leave out [Present] where it does not use the swap chain's buffers\n");
	}
}

static void repeat_present_list()
{
	static VariableWriteLog repeat_writes;
	static PoolUndoLog pool_states;
	static std::vector<DirectX::XMFLOAT4> params_kept;
	Profiling::Spike::Scope spike(Profiling::Spike::COMMAND_LIST, L"[Present] of the game's frame run again");

	InterlockedIncrement64(&dx12_stats.present_reruns);

	repeat_writes.clear();
	pool_states.clear();
	pool_undo_epoch++;
	variable_write_log = &repeat_writes;
	pool_undo_log = &pool_states;

	// The first value noted for a variable is the one from before
	command_list_trace_step = "as before [Present] of the game's frame, for it to run again for a picture frame generation added";
	for (auto write = frame_writes.rbegin(); write != frame_writes.rend(); ++write) {
		LogVariableWrite(write->first);
		TraceVariableSet(write->first, write->second);
		*write->first = write->second;
	}
	command_list_trace_step = NULL;
	for (auto &pool : frame_pools) {
		pool.first->SaveStateForUndo();
		pool.first->RestoreState(pool.second);
	}
	params_kept = G->iniParams;
	set_params(params_seen);

	if (!++presentation_serial)
		presentation_serial = 0x80000000u;
	CommandListFrame pre = pre_frame, post = post_frame;
	pre.limit_frame = post.limit_frame = presentation_serial;

	// Post right away too: the draws of the game must not see the
	// variables of the repeat, and the lock is let go of for the present.
	// What it sets free of resources, such as references, is kept.
	command_list_trace_run = "[Present] run again for a picture frame generation added, with no frame boundary known";
	command_list_trace_undone = true;
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->present_command_list, NULL, false, &pre);
	G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true, &post);
	command_list_trace_run = NULL;
	command_list_trace_undone = false;

	variable_write_log = NULL;
	pool_undo_log = NULL;
	command_list_trace_step = "as before [Present] ran again for a picture frame generation added";
	for (auto write = repeat_writes.rbegin(); write != repeat_writes.rend(); ++write) {
		TraceVariableSet(write->first, write->second);
		*write->first = write->second;
	}
	command_list_trace_step = NULL;
	for (auto pool = pool_states.rbegin(); pool != pool_states.rend(); ++pool)
		pool->first->RestoreState(pool->second);
	set_params(params_kept);
}

// [Present] for a picture presented apart from the boundary of the game's
// frame: run as it would have at the boundary, with the variables, ini params
// and pool slots of the snapshot, and undone after. What the commands that
// only this pass runs write to variables at the first picture of a frame is
// kept, so that it has its effect once per frame. Without a picture, for a
// frame that none was presented of (settle_frame): the same with no buffer of
// the swap chain to use.
static void presentation_pass(bool picture)
{
	static VariableWriteLog writes;
	static PoolUndoLog pools;
	static CustomResourceUndoLog resources, resources_kept;
	static std::vector<float*> keep;
	static std::vector<CustomResource*> keep_resources;
	static std::vector<std::pair<float*, float>> kept;
	static std::vector<DirectX::XMFLOAT4> params_kept;

	// A present has come for the frame, whatever is run for it
	snapshot.awaited = false;
	if (dx12_mods_disabled || !snapshot.number || snapshot.generation != config_generation
	    || snapshot.params.size() != G->iniParams.size() || !presentation_needed())
		return;
	// What the variables were at the boundary is not known in full
	if (variable_boundary_log_overflowed)
		return;
	if (picture && dx12_present_fault == 1 && snapshot.left && !snapshot.presented)
		return;
	if (snapshot.presented && snapshot.left_buffers) {
		skip_present_list();
		return;
	}
	Profiling::Spike::Scope spike(Profiling::Spike::COMMAND_LIST, L"[Present] for the picture presented");

	const bool first = !snapshot.presented;
	if (!first)
		InterlockedIncrement64(&dx12_stats.present_reruns);

	writes.clear();
	pools.clear();
	keep.clear();
	keep_resources.clear();
	kept.clear();
	pool_undo_epoch++;
	variable_write_log = &writes;
	pool_undo_log = &pools;
	custom_resource_undo_log = &resources;

	// Not by LogVariableWrite, which notes for since_boundary as well. What
	// the commands write from here on is noted there like any other write,
	// for the next picture of the frame to have put back too: the writes
	// are undone below, but for those that are kept.
	command_list_trace_step = "as at the boundary of the game's frame, for [Present] to run for a picture";
	for (size_t noted = since_boundary.size(); noted--;) {
		const std::pair<float*, float> write = since_boundary[noted];

		if (*write.first != write.second) {
			TraceVariableSet(write.first, write.second);
			writes.emplace_back(write.first, *write.first);
			*write.first = write.second;
		}
	}
	for (auto &value : snapshot.values) {
		if (*value.first != value.second) {
			TraceVariableSet(value.first, value.second);
			writes.emplace_back(value.first, *value.first);
			*value.first = value.second;
		}
	}
	if (!verify_values.empty()) {
		for (auto &value : verify_values) {
			if (!memcmp(value.first, &value.second, sizeof(float)))
				continue;
			// A write that was not noted: what it is of is told in
			// vk_perf.txt, and the variable put back all the same
			if (!dx12_perf.written_differed++) {
				for (const auto &variable : command_list_globals) {
					if (&variable.second.fval == value.first) {
						WideCharToMultiByte(CP_UTF8, 0, variable.first.c_str(), -1, dx12_perf_differed,
							sizeof(dx12_perf_differed) - 1, NULL, NULL);
						break;
					}
				}
			}
			writes.emplace_back(value.first, *value.first);
			*value.first = value.second;
		}
		dx12_perf.written_checked++;
		verify_values.clear();
	}
	for (auto &pool : snapshot.pools) {
		pool.first->SaveStateForUndo();
		pool.first->RestoreState(pool.second);
	}
	for (auto &resource : snapshot.resources) {
		SaveCustomResourceForUndo(resource.custom_resource);
		RestoreCustomResource(resource);
	}
	command_list_trace_step = NULL;
	params_kept = G->iniParams;
	set_params(snapshot.params);

	if (!++presentation_serial)
		presentation_serial = 0x80000000u;
	CommandListFrame pre = snapshot.pre, post = snapshot.post;
	pre.limit_frame = post.limit_frame = presentation_serial;
	variable_keep_log = first ? &keep : NULL;
	custom_resource_keep_log = first ? &keep_resources : NULL;
	// Without a picture there is no buffer of the swap chain either
	const bool boundary_commands_before = boundary_commands;
	if (!picture)
		boundary_commands = no_picture = true;
	command_list_trace_run = !picture ? "the presentation pass without a picture, for a frame none was presented of"
		: first ? "the presentation pass, the first picture of the frame" : "the presentation pass, a later picture of the frame";
	command_list_trace_undone = true;
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->present_command_list, NULL, false,
		&pre, CommandListPass::PRESENTATION);
	const size_t kept_before_input = keep.size();
	G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true,
		&post, CommandListPass::PRESENTATION);
	command_list_trace_run = NULL;
	command_list_trace_undone = false;
	boundary_commands = boundary_commands_before;
	no_picture = false;
	variable_keep_log = NULL;
	custom_resource_keep_log = NULL;
	variable_write_log = NULL;
	pool_undo_log = NULL;
	custom_resource_undo_log = NULL;
	const bool left_buffers = !back_buffer_used();

	for (size_t i = 0; i < keep.size(); i++) {
		// What a key wrote at the boundary it wrote after [Present], and
		// before the post commands (boundary_input)
		if (i < kept_before_input
		    && std::binary_search(snapshot.input_written.begin(), snapshot.input_written.end(), keep[i])) {
			dx12_perf.input_stayed++;
			continue;
		}
		kept.emplace_back(keep[i], *keep[i]);
	}
	for (CustomResource *resource : keep_resources)
		resources_kept.push_back(SaveCustomResourceState(resource));
	command_list_trace_step = "as before [Present] ran for the picture, now that it has";
	for (auto write = writes.rbegin(); write != writes.rend(); ++write) {
		TraceVariableSet(write->first, write->second);
		*write->first = write->second;
	}
	for (auto pool = pools.rbegin(); pool != pools.rend(); ++pool)
		pool->first->RestoreState(pool->second);
	for (auto resource = resources.rbegin(); resource != resources.rend(); ++resource)
		RestoreCustomResource(*resource);
	ReleaseCustomResourceStates(resources);
	set_params(params_kept);
	command_list_trace_step = "as a command that only the pictures run left it in [Present] for the first picture of the frame, which is kept";
	for (auto &variable : kept) {
		TraceVariableSet(variable.first, variable.second);
		*variable.first = variable.second;
	}
	for (auto &resource : resources_kept)
		RestoreCustomResource(resource);
	ReleaseCustomResourceStates(resources_kept);
	command_list_trace_step = NULL;

	if (first) {
		snapshot.presented = true;
		snapshot.left_buffers = left_buffers;
	}
	Dx12DrawPathEngineRan();
}

static void config_changed()
{
	config_generation++;
	invalidate_replay();
	invalidate_snapshot();
}

// HackerSwapChain::RunFrameActions without what needs a D3D11 swap chain:
// frame analysis. With external set, the boundary pass ran [Present] and the
// input of the game's frame.
static void frame_actions(bool frames_by_submission, bool external, uint64_t ticks)
{
	HackerDevice *device = dx12_shim->hacker_device;
	bool new_event;

	if (external) {
		invalidate_replay();
		new_event = boundary_input_event;
		boundary_input_event = false;
	} else {
		if (!frames_by_submission && last_frame_ticks)
			G->gFrameTime = (ticks - last_frame_ticks) / 1'000'000.0f;
		if (!dx12_mods_disabled)
			run_present_list_for_frame();
		else
			invalidate_replay();
		new_event = frame_input_actions(device);
	}
	last_frame_ticks = ticks;

	VideoFrameEnd(nullptr);
	if (G->gReloadConfigPending) {
		const ULONGLONG reload_started = GetTickCount64();

		config_changed();
		if (ReloadConfig(device)) {
			Dx12EventNote("The configuration was read again in %llu ms", GetTickCount64() - reload_started);
			Dx12DrawPathConfigReloaded();
			VkModsConfigReloaded();
			Dx12WatchDevice(dx12_shim->device);
		}
	}

	if (G->gConfigInitialized) {
		if (G->gTime.load(std::memory_order_relaxed) - G->gSettingsSaveTime > G->gSettingsAutoSaveInterval)
			SavePersistentSettings(false, true);
	} else if (G->gTime.load(std::memory_order_relaxed) > G->gConfigInitializationDelay) {
		const ULONGLONG load_started = GetTickCount64();
		G->gConfigInitialized = true;
		config_changed();
		if (ReloadConfig(device)) {
			Dx12EventNote("The configuration was read in %llu ms, with nothing presented meanwhile", GetTickCount64() - load_started);
			Dx12DrawPathConfigReloaded();
			VkModsConfigReloaded();
			Dx12WatchDevice(dx12_shim->device);
		}
	}
	// Only once ReloadConfig has parsed the mods' ShaderRegex sections
	if (G->gConfigInitialized)
		dx12_config_loaded = true;

	if (!external) {
		if (!frames_by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
		dx12_shim->hacker_context->ResetCallCounters();
	}

	if (G->hunting != HUNTING_MODE_ENABLED)
		return;

	if (new_event)
		G->huntTime = time(NULL);
	if (difftime(time(NULL), G->huntTime) > 60) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
		TimeoutHuntingBuffers();
		LeaveCriticalSection(&G->mCriticalSection);
	}
}

uint64_t Dx12PresentBegin(Dx12SwapChain *swap_chain)
{
	Dx12ShimLock();
	if (pending_present && swap_chain == presenting) {
		pending_interrupted = true;
		invalidate_replay();
		Dx12ShimUnlock();
		return 0;
	}
	bool active = begin(swap_chain);
	if (active) {
		run_deferred_boundary();
		Dx12PerfScope perf(DX12_PERF_PRESENT);
		pending_present = ++present_serial;
		pending_interrupted = false;
		const uint64_t ticks = GetSystemTicks();
		const bool by_submission = VkModsFramesBySubmission(ticks);
		const RenderFrameStamp boundary = external_boundary(ticks);
		const bool external = boundary.number != 0;
		const uint64_t draws = swap_chain->mQueue->mDevice->mSubmittedDraws.load(std::memory_order_relaxed);
		const PresentFrame frame = timeline.Classify(ticks, draws, boundary);
		const bool new_frame = frame != PresentFrame::Repeat;
		// The presentation pass runs post together with [Present]
		pending_post = new_frame && !external;
		G->gTime.store((ticks - G->ticks_at_launch) / 1'000'000.0f, std::memory_order_relaxed);
		G->gSystemTickCount = ticks;
		G->gFPSCounter.Update(ticks);
		ReleaseIdleReadBuffers();

		if (resolution_known)
			dx12_shim->shim_context->RSSetViewports(1, &viewport);
		if (new_frame) {
			Dx12ShimMakeComputePipelinesAhead();
			frame_actions(by_submission, external, ticks);
		}
		if (external) {
			presentation_pass(true);
		} else if (!new_frame && !dx12_mods_disabled && present_seen_valid && params_seen.size() == G->iniParams.size()) {
			if (present_left_buffers)
				skip_present_list();
			else
				repeat_present_list();
		}

		Profiling::Spike::sample_mod_state();
		if (desktop_channel_enabled)
			DesktopChannelFrame(dx12_shim->hacker_device, NULL, vk_mods_active ? DesktopProtocol::RENDER_VULKAN : DesktopProtocol::RENDER_D3D12);
		if (!G->suppress_overlay)
			Dx12DrawOverlay();
		G->suppress_overlay = false;

		Dx12ShimFramePresented();
		if (new_frame && !external)
			Dx12DrawPathFrameEnded();
		submit();
		if (new_frame)
			Dx12FrameDumpFramePresented();
		phase_buffer = UINT_MAX;
	} else if (!dx12_shim && !G->gConfigInitialized
	    && (GetSystemTicks() - G->ticks_at_launch) / 1'000'000.0f > G->gConfigInitializationDelay) {
		// Load the overrides for hash comparison even without a rendering shim.
		LoadSkippedIncludes();
	}
	const uint64_t serial = active ? pending_present : 0;
	Dx12ShimUnlock();
	return serial;
}

void Dx12PresentEnd(Dx12SwapChain *swap_chain, uint64_t serial, HRESULT result)
{
	Dx12ShimLock();
	if (!serial || serial != pending_present || swap_chain != presenting) {
		run_deferred_boundary();
		Dx12ShimUnlock();
		return;
	}
	pending_present = 0;
	if (FAILED(result)) {
		static HRESULT noted;

		if (noted != result) {
			noted = result;
			Dx12EventNote("*** A present of the D3D12 swap chain failed with 0x%x, the device gives 0x%x as the reason it is removed for: "
				"mods and F10 stop with it", result, dx12_shim ? dx12_shim->device->GetDeviceRemovedReason() : 0);
		}
	}
	if (FAILED(result) || pending_interrupted) {
		invalidate_replay();
	} else if (pending_post && !dx12_mods_disabled) {
		Dx12PerfScope perf(DX12_PERF_PRESENT);

		G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;
		if (!select_present_buffer(swap_chain)) {
			// Post commands can use the next back buffer and need its present queue.
			invalidate_replay();
		} else {
			post_frame = command_list_frame();
			variable_write_log = frame_writes_open ? &frame_writes : NULL;
			pool_undo_log = frame_writes_open ? &frame_pools : NULL;
			command_list_trace_run = "the post commands of [Present] after a present, with no frame boundary known";
			RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true);
			command_list_trace_run = NULL;
			variable_write_log = NULL;
			pool_undo_log = NULL;
			if (frame_writes_open && back_buffer_used())
				present_left_buffers = false;
		}
		frame_writes_open = false;
		Dx12DrawPathEngineRan();
		submit();
		phase_buffer = UINT_MAX;
	}
	run_deferred_boundary();
	Dx12ShimUnlock();
}
