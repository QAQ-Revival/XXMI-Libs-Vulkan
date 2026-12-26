#pragma once

#include <atomic>
#include <vector>

#include <intrin.h>
#include <d3d11_1.h>

#include "Dx12Common.h"

// The 3DMigoto engine (command lists, resource loading, overrides) only knows
// D3D11. On D3D12 it is given a D3D11 device and context of our own making,
// the shim, which turn what it asks for into D3D12 objects and commands:
//
//   ShimDevice, ShimObjects   D3D11 objects backed by D3D12 ones
//   ShimContext               the bindings the engine has set, and the calls
//                             that act on them
//   ShimPipeline              what a draw needs made out of those bindings:
//                             root signature, pipeline state, descriptors
//   Bridge (this)             where the resulting commands go, and the
//                             lifetime of everything they refer to
//
// The commands are recorded to a command list of our own that is executed on
// the game's queue when the frame is presented (PresentPass). Anything those
// commands use must outlive their execution, which is tracked with one fence:
// every submission signals the next value, and whatever was retired while
// recording for a submission is only freed once its value has been reached.
//
// The engine and everything here only do one thing at a time. With the game
// recording command lists on several threads and presenting on another, that
// takes a lock: whoever calls into the engine or the shim holds Dx12ShimLock.
//
// Besides the frame's own work at present, the engine gets to run for draws
// of the game it has overrides for (DrawPath). What it draws then goes to the
// game's command list, which is executed whenever the game sees fit, and the
// following keeps that safe:
//
//   - Our own list is submitted before the game has any of its lists
//     executed (Dx12ShimFlush, for the queue proxy), so whatever a mod
//     resource needed done to it has been executed by the time a game list
//     uses it. Not when the draw is done with: a submission costs more than
//     the draws of a frame that set one off can afford one each. A list
//     executed on another queue than ours has that queue wait for ours,
//     and where it cannot the mods are kept from its lists
//     (Dx12ShimQueueWaits).
//   - Each submission leaves our resources in COMMON. Game-list reads
//     use promotion except for depth textures. Writes use barriers on a
//     backing resource the list has not read.
//     When the backing is renamed, any preserved contents are copied on
//     the game's list so the copy follows preceding writes on that list.
//   - What a game list uses is pinned to it (Dx12ShimPin), and lives until
//     every execution of that list is done: a fence of ours on the queue it
//     was executed on says when. A bundle's pins pass to the list that
//     executes it.
//   - A game list reads a resource of ours as it was when the draw was
//     recorded, although our list writes it later and is executed first:
//     while a list that has not been executed uses a resource, a write to
//     it goes to a fresh D3D12 resource with the same contents instead
//     (ShimRenameResource), and the lists keep the old one.

class Dx12CommandQueue;
class Dx12Device;
class Dx12GraphicsCommandList;
class HackerContext;
class HackerDevice;
class ShimContext;
class ShimDevice;
struct ShimResource;
struct ShimView;

enum Dx12ShimBackend {
	DX12_SHIM_BACKEND_D3D12 = 0,
	DX12_SHIM_BACKEND_VULKAN,
};

struct Dx12Shim {
	Dx12ShimBackend backend;
	// Both D3D12 interfaces are NULL on the Vulkan backend.
	ID3D12Device *device;
	// The game's queue our commands are executed on
	ID3D12CommandQueue *queue;

	ShimDevice *shim_device;
	ShimContext *shim_context;
	HackerDevice *hacker_device;
	HackerContext *hacker_context;
	bool hardware_adapter;
};

// Published before [Constants] runs so its commands can use the host.
extern Dx12Shim *dx12_shim;

static inline bool ShimNative()
{
	return dx12_shim && dx12_shim->backend == DX12_SHIM_BACKEND_VULKAN;
}

bool ShimCreateNativeHost(bool hardware_adapter);
void ShimDetachNativeHost();
bool ShimPrepareAccess(ShimResource *resource, bool write, bool overwrite, bool *retry = nullptr);

// Set when the DLL is being unloaded. What the engine keeps in static
// variables is released after that, when neither the D3D12 objects behind it
// nor our own state can be relied on any more, so from then on the objects
// of the shim are left to the process going away.
extern std::atomic<bool> dx12_unloading;

// Set once a D3D11 swap chain of ours has presented a frame. Creating one is
// not enough to go by: overlays make swap chains they never present, to find
// the methods to hook.
extern std::atomic<bool> dx12_d3d11_presented;

// Whether the game is taken to be a D3D11 game, where a D3D12 device belongs
// to an overlay or a driver layer and neither that nor the D3D11 engine
// expects the D3D12 side to step in. A D3D11 present before the shared engine
// was created keeps the extended rendering paths from taking over.
bool Dx12IsD3D11Game();
// For each present of a D3D11 swap chain, before anything is run for it:
// settles whether the game presents with D3D11, see there
void Dx12D3D11Presents();

class HackerContext;
// Whether the mods belong to the shared engine of a Vulkan game and the
// context is not that engine's, but of a D3D11 device someone else made, such
// as the one a driver presents the game's frames with from some time on. The
// shaders and resources of the mods were made on the engine's device then, and
// handing them to another crashes in the driver. Can be called without the
// shim's lock.
bool Dx12ModsBelongElsewhere(const HackerContext *context);

bool Dx12ShimCreate(Dx12Device *device, Dx12CommandQueue *queue, bool hardware_adapter);
// Orders the next submission after the previous queue's last shim fence.
bool Dx12ShimSetQueue(ID3D12CommandQueue *queue);

void Dx12ShimNotImplemented(const char *method, bool *reported);

enum class Dx12LockAcquisition { Immediate, Contended };
Dx12LockAcquisition Dx12ShimLock();
void Dx12ShimUnlock();
// By the calling thread
bool Dx12ShimLockHeld();

// A call that destroys something of a driver's can wait in the kernel for what
// another thread is to do, and that thread may be waiting for the lock. One
// game stopped for good that way: vkFreeMemory of the memory of a texture of a
// mod never came back from D3DKMTDestroyAllocation2, called at a present of
// the game's device with the lock held. So with the lock, what is to go is
// only taken out of use and left on a list, and this is set. A Vulkan game
// also needs the presenting thread itself free to hand the next picture to
// the driver, so Dx12ShimUnlock hands those batches to a single worker.
// What vk/VkDrawPath.cpp leaves is on a list of its own (VkModsTakeDoomed),
// the last references to objects of the D3D12 device that were kept until the
// GPU was done with them (Dx12ShimDeferRelease) on one here.
extern bool dx12_shim_doomed;

// One worker per Vulkan device. Start and detach under the shim lock.
// Drain after dropping the shim and variant locks, before vkDestroyDevice.
struct Dx12ReleaseQueue;
bool Dx12StartReleaseQueue();
Dx12ReleaseQueue *Dx12DetachReleaseQueue();
void Dx12DrainReleaseQueue(Dx12ReleaseQueue *queue);

// What the thread that holds the lock is at where it may wait for long, and
// since when by GetTickCount64: for the lines vk_events.txt gets once nothing
// has been presented for a while (stall_watch_thread), from a thread that can
// take no lock to ask. Around the wait, by the thread with the lock; a thread
// without it changes nothing. Also around what is long with the lock held
// without waiting for anything, the parts of a frame boundary and the engine
// run for a draw: the lines are to say where a thread that never comes back
// is, and it was in none of the waits the one time that happened. A thread
// that takes the lock starts with nothing noted, and one that has let go of it
// puts nothing back: the thread that took the lock next had its own noted by
// then, and was left for good with what this one put back over it, which is
// how a present that never came back was told as a draw of 71 s before.
extern const char *volatile dx12_shim_doing;
extern volatile ULONGLONG dx12_shim_doing_since;
struct Dx12ShimDoing {
	const char *previous;
	ULONGLONG previous_since;
	bool held;

	Dx12ShimDoing(const char *what) : held(Dx12ShimLockHeld())
	{
		if (!held)
			return;
		previous = dx12_shim_doing;
		previous_since = dx12_shim_doing_since;
		dx12_shim_doing_since = GetTickCount64();
		dx12_shim_doing = what;
	}
	~Dx12ShimDoing()
	{
		if (!held || !Dx12ShimLockHeld())
			return;
		dx12_shim_doing = previous;
		dx12_shim_doing_since = previous_since;
	}
	// The next part of the same
	void Now(const char *what)
	{
		if (!held)
			return;
		dx12_shim_doing_since = GetTickCount64();
		dx12_shim_doing = what;
	}
};
// The section of the command list being run that no command of another runs,
// by the thread with the lock, and since when: NULL while none is. It is the
// text the list has itself, which a configuration read again frees, so that
// begins with Dx12ShimListForgotten, and whoever reads the text from another
// thread has to count on it being gone all the same (stall_text).
extern const wchar_t *volatile dx12_shim_list;
extern volatile ULONGLONG dx12_shim_list_since;
void Dx12ShimListForgotten();

// The result of a list's Close(), of the game's or ours
void Dx12LogCloseFailure(ID3D12GraphicsCommandList *list, HRESULT hr);

// Moves what the debug layer has said since the last call to our log. Does
// nothing unless the device was created with dx12_debug_layer. Where the
// debug layer takes a callback, the first call registers one, which logs each
// message in the thread of the call it is about, as the message that removes
// the device would otherwise be lost with the process.
void Dx12LogDebugMessages();

// The command list to record to. Stays valid until the next submission.
ID3D12GraphicsCommandList* Dx12ShimList();
// Set state after opening the shim's command list.
void Dx12ShimSetComputeRootSignature(ID3D12RootSignature *signature);
void Dx12ShimSetPipelineState(ID3D12PipelineState *pipeline);
// One executed before it in the same submission, for what is only known by
// then and is to be in place for all of it. Its transitions are not tracked:
// a resource the submission has not transitioned yet starts it in the state
// ShimResource::state has, and it is to be left in that. NULL if it could not
// be made.
ID3D12GraphicsCommandList* Dx12ShimEarlyList();
// Has Dx12ShimSubmit call the function first, with the lock held
void Dx12ShimBeforeSubmit(void (*callback)());
// Has the queue execute what was recorded, if anything. read_elsewhere is for
// a submission that another device is to wait for by the fence before it
// reads resources of the mods where this device has them: with nothing
// recorded, the fence is then still signalled anew if any resource is on its
// way into the memory of the GPU, once it is there.
void Dx12ShimSubmit(bool read_elsewhere = false);
// Has the queue wait for the fence of another device to reach the value
// before it executes the next submission that has anything recorded
void Dx12ShimWaitFence(ID3D12Fence *fence, UINT64 value);
// Waits for the submitted work to finish or returns a failure HRESULT. A wait
// the queue is not known to get past is given up after a short time while
// other threads are blocked on the lock.
HRESULT Dx12ShimSubmitAndWait(bool read_elsewhere = false);
// The same for the work submitted up to the fence value, with the lock held.
// what names the wait in the spike log.
HRESULT Dx12ShimWait(UINT64 value, const wchar_t *what);
// The fence the queue signals after what was submitted, and the last value it
// was told to. Shared where supported, for a Vulkan device to wait for.
ID3D12Fence* Dx12ShimFence(UINT64 *signalled);
// Before giving another device a GPU wait, check that Signal succeeded.
bool Dx12ShimEnsureSignal(UINT64 value);
// Dx12ShimSubmit for a caller without the lock, which is only taken if there
// is anything to submit: the queue proxy, before it hands lists to the queue
void Dx12ShimFlush();

// The fence value that will be signalled once the commands being recorded now
// have been executed
UINT64 Dx12ShimPendingFence();
bool Dx12ShimFenceReached(UINT64 value);
// The fence reaches the value of a submission that failed to close too, but
// nothing of it was executed: what it was to copy is not there
bool Dx12ShimSubmissionDiscarded(UINT64 value);
// Counts submissions, which delimit the lifetime of allocations from Dx12ShimUpload.
extern UINT dx12_shim_epoch;

// Releases the object once nothing recorded so far can still be using it
void Dx12ShimDeferRelease(IUnknown *object);
// With the shim lock held, releases completed references without waiting or retiring queues.
bool Dx12ShimReclaimRetired();

// Memory the GPU can read, valid for the commands of this submission. *buffer
// and *offset say where it is for a copy, *va for a view.
BYTE* Dx12ShimUpload(UINT64 size, UINT64 alignment, ID3D12Resource **buffer, UINT64 *offset, UINT64 *va);

// Descriptors a shader can be given, valid for the commands of this
// submission. Both make their heap one of the two current ones, which the
// next Dx12ShimBindHeaps sets on the list.
D3D12_CPU_DESCRIPTOR_HANDLE Dx12ShimAllocViews(UINT count, D3D12_GPU_DESCRIPTOR_HANDLE *gpu);
// Identifies the current view heap, including when it is recycled.
UINT64 Dx12ShimViewHeapGeneration();
// Makes sure the next count calls of Dx12ShimSamplerTable end up in one heap
bool Dx12ShimReserveSamplers(UINT count);
// A table of count samplers, reused if the same table was asked for before
D3D12_GPU_DESCRIPTOR_HANDLE Dx12ShimSamplerTable(const D3D12_CPU_DESCRIPTOR_HANDLE *samplers, UINT count);
void Dx12ShimBindHeaps();
extern UINT dx12_shim_view_increment;

// Descriptors that stay where they are for as long as the view or sampler
// they belong to lives. Not visible to shaders: Dx12ShimAllocViews gets a copy.
D3D12_CPU_DESCRIPTOR_HANDLE Dx12ShimAllocDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE type);
void Dx12ShimFreeDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE handle);

// Records the barrier that takes a resource of ours to the state, if it is
// not there already. Read states accumulate, as a resource may be read in
// several ways by one draw. False if there is nothing the GPU may use: no
// resource, or one that is not ready (ShimNotReady), which whatever was to
// use it leaves out. overwrite is for a write that will cover all of the
// resource, which then need not keep what it held if it is renamed for it.
bool Dx12ShimTransition(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite = false);
bool Dx12ShimTransitionSubresource(ShimResource *resource, UINT subresource, D3D12_RESOURCE_STATES state,
		bool overwrite = false);
bool Dx12ShimTransitionView(const ShimView *view, D3D12_RESOURCE_STATES state, UINT planes = UINT_MAX, bool *retry = nullptr);
bool Dx12ShimTransitionDepthStencil(const ShimView *view);
void Dx12ShimSetState(ShimResource *resource, D3D12_RESOURCE_STATES state);
void Dx12ShimForgetResource(ShimResource *resource);

// D3D12 keeps what mods load in the GPU's memory for good, where D3D11 has
// the driver page out what goes unused. So once the process uses more than
// G->dx12_evict_budget_percent of its budget, the mod resources unused for
// G->dx12_evict_idle_seconds are evicted (Dx12ShimEvictIdle), and the next
// use has them made resident again, on the GPU's time where it can be as for
// Dx12ShimCreateResource: Dx12ShimTransition, which every use goes
// through, calls Dx12ShimUseResource first, as does whatever records a write
// of the resource without it. False if it stays evicted.
bool Dx12ShimUseResource(ShimResource *resource);
// Adds a resource with memory of its own to those that may be evicted, or
// takes it away
void Dx12ShimTrackResidency(ShimResource *resource, bool tracked);
struct Dx12ResourceCreationTiming {
	INT64 create_ticks = 0;
	INT64 residency_lock_ticks = 0;
	INT64 residency_request_ticks = 0;
	unsigned create_calls = 0;
	bool residency_requested = false;
};

// A committed resource of the default heap in the common state, which may
// only become resident on the GPU's time: whatever executes it on a queue
// calls Dx12ShimResidencyWait for that queue first. A list of the game can
// only use it with a pin on it (Dx12ShimPin), so only those wait.
HRESULT Dx12ShimCreateResource(const D3D12_RESOURCE_DESC *desc, ID3D12Resource **resource,
		Dx12ResourceCreationTiming *timing = nullptr);
void Dx12ShimResidencyWait(ID3D12CommandQueue *queue);
// For a resource whose memory another device is about to be given, which no
// queue waits for: whether it is in the memory of the GPU, asked back first
// if it is evicted. resident says whether it was there at once; if not, the
// calling thread waits for it for up to wait_ms, and wait_ticks is added how
// long that took. False if it is still not there, or cannot be brought back.
bool Dx12ShimAwaitResident(ShimResource *resource, DWORD wait_ms, bool *resident, LONGLONG *wait_ticks);
// For a resource of the game that a list of ours is about to read, see
// Dx12GameEvict: has it made resident if the game has it evicted, on the
// GPU's time where that can be. False if it stays evicted, and the read has to
// be left out.
bool Dx12ShimReadGameResource(ID3D12Resource *resource);
// What the process uses of the GPU's local memory and the budget it has, as
// the system counts them
bool Dx12ShimProcessMemory(DXGI_QUERY_VIDEO_MEMORY_INFO *info);
// For a report of a removed device: which resources of the mods are at the
// address of a page fault or among the allocations DRED found there
void Dx12ShimNoteFault(UINT64 va, const std::vector<const void*> &objects, void (*note)(const char *format, ...));

// Keeps the object alive until the game's list has been executed, as often
// as it is, or has been reset without being executed. False if the list had
// it pinned already.
bool Dx12ShimPin(Dx12GraphicsCommandList *list, IUnknown *object);
// For the queue proxy, after Dx12ShimFlush and before it hands the queue lists
// that use something of the mods, or any at all while the queue is one of
// dx12_unordered_queues. A queue that is not ours is made to wait for what
// ours was handed for the lists: needed is the highest mShimFence of those
// lists.
//
// Where that could leave the two queues waiting for each other, the lists go
// without the wait and the mods are left out of the queue's lists from when
// they are recorded (Dx12DrawPipelineWanted): for a number of frames that
// doubles each time it could not wait again soon after, and starts over from
// the shortest once it could wait for a few times as long, and for as long
// after as it still could not wait.
void Dx12ShimQueueWaits(ID3D12CommandQueue *queue, UINT64 needed, bool uses_mods);
bool Dx12ShimQueueUnordered(ID3D12CommandQueue *queue);
// For the queue proxy, after it has handed lists to the queue: pins is what
// the lists use, referenced once for this execution, and first the pins of
// the lists executed for the first time since they were recorded
void Dx12ShimPinsExecuted(ID3D12CommandQueue *queue, std::vector<IUnknown*> *pins, std::vector<IUnknown*> *first);
// For a list that drops what it recorded, and whether it had been executed
void Dx12ShimPinsAbandoned(std::vector<IUnknown*> *pins, bool executed);
// For a list that executes a bundle: what the bundle pinned is pinned to the
// list too, as it is the list's execution that uses it. The bundle keeps its
// own pins and uses until it is reset.
void Dx12ShimPinsInherited(Dx12GraphicsCommandList *list, Dx12GraphicsCommandList *bundle);

// Makes a resource of ours usable by a game list that is being recorded.
// A write still pending on another list must complete before it can be read.
bool Dx12ShimUseOnGameList(ShimResource *resource, Dx12GraphicsCommandList *list);

class Dx12GameListResources {
	struct Access {
		ID3D12Resource *resource;
		UINT subresource;
		D3D12_RESOURCE_STATES state;
		bool restore_common = false;
	};
	std::vector<Access> accesses;
	std::vector<D3D12_RESOURCE_BARRIER> restores;
	std::vector<ShimResource*> writes;

	bool Prepare(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite);
	bool TransitionResource(ShimResource *resource, UINT subresource, D3D12_RESOURCE_STATES state);

public:
	Dx12GraphicsCommandList *const list;
	explicit Dx12GameListResources(Dx12GraphicsCommandList *list) : list(list) {}
	Dx12GameListResources(const Dx12GameListResources &) = delete;
	Dx12GameListResources &operator=(const Dx12GameListResources &) = delete;
	~Dx12GameListResources();

	ID3D12Resource *TransitionGameTexture(ID3D11Resource *texture, D3D12_RESOURCE_STATES state);
	bool Transition(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite = false);
	bool TransitionView(const ShimView *view, D3D12_RESOURCE_STATES state);
	void CommitWrites();
};
// As Dx12ShimBufferAddress, for a game list. size is how much can be read
// from the address, which for a buffer without a resource is its size rounded
// up to what a constant buffer view takes.
UINT64 Dx12ShimGameBufferAddress(ID3D11Buffer *buffer, Dx12GraphicsCommandList *list, UINT *size);
// The same for a view of elements of stride bytes, which needs the resource
// and has to start at a whole number of them: size bytes of the buffer's
// contents are at offset in *resource.
bool Dx12ShimGameBufferView(ID3D11Buffer *buffer, Dx12GraphicsCommandList *list, UINT stride, ID3D12Resource **resource,
		UINT64 *offset, UINT *size);

// Whether the resource is a constant buffer of the game. There is one object
// for all of those of a stage, register and size, which stands for the one the
// draw in the scope has there (DrawPath): a reference to it kept for another
// draw is to that draw's buffer by then.
bool Dx12ShimIsGameConstants(ID3D11Resource *resource);

// Once per present, with the lock held
void Dx12ShimFramePresented();

// A line in vk_events.txt next to the DLL, whatever log_level is: for what
// happens once or rarely in a run and decides whether mods are there at all,
// such as the devices being made, the engine being set up or not, how long the
// configuration took to read, and a present failing. The file is opened for
// the line and closed again, and nothing is written from a frame that is like
// the one before it. Started over once it has grown to a quarter of a megabyte.
void Dx12EventNote(const char *format, ...);

// [Rendering] dx12_present_fault, for trying what dx12/PresentPass.cpp does
// for a frame of the game that no picture is presented of: with 1, the
// presents that come for a frame whose [Present] left commands for a picture
// are taken as not having come. With 2, a frame whose first picture comes
// late or not at all is left as it was before either was looked after, and a
// chain of conditions folded into a batch of copies keeps its block from
// running whole at the frame boundary, as it did then: what a mod loses by
// that is to be seen again, with dx12_trace_variables. For development.
extern int dx12_present_fault;

// Where the time of the engine goes, summed for a line of vk_perf.txt next to
// the DLL. One is written every ten seconds for as long as the D3D12 swap
// chain presents, whatever log_level is: a frame rate that has dropped is to be
// told apart by its parts in the run it dropped in, without a diagnosis that
// slows it further. Times are in ticks of the time stamp counter, which takes a
// few nanoseconds to read.
enum Dx12PerfPart {
	// Threads waiting for the lock, whatever for
	DX12_PERF_LOCK_WAIT,
	// The lock held by anyone: all the engine does is within this
	DX12_PERF_LOCK_HELD,
	// The engine run for a draw of the game (VkModsDraw)
	DX12_PERF_DRAWS,
	// Before a submission of the game: bringing over what the mods copied
	DX12_PERF_TRANSFERS,
	// A thread waiting for the D3D12 device to be done
	DX12_PERF_GPU_WAIT,
	// Closing and executing the command list of the mods
	DX12_PERF_SUBMIT,
	// [Present] at the boundary of the game's frame
	DX12_PERF_BOUNDARY,
	// All that is run for a present of the D3D12 swap chain, before and after
	DX12_PERF_PRESENT,
	// Reading constant buffers of the game
	DX12_PERF_CONSTANTS,
	// Reading storage buffers of the game and uploading what changed
	DX12_PERF_STORAGE,
	DX12_PERF_PARTS
};
// What the boundary pass of [Present] is made of
enum Dx12PerfBoundary {
	DX12_PERF_BOUNDARY_INPUT,
	// Noting what the variables, ini params and pools are
	DX12_PERF_BOUNDARY_SNAPSHOT,
	DX12_PERF_BOUNDARY_PRESENT,
	DX12_PERF_BOUNDARY_ACTIVITY,
	// The post commands
	DX12_PERF_BOUNDARY_POST,
	DX12_PERF_BOUNDARY_REST,
	DX12_PERF_BOUNDARY_PARTS
};
struct Dx12Perf {
	// With the lock held
	UINT64 ticks[DX12_PERF_PARTS], count[DX12_PERF_PARTS];
	UINT64 boundary[DX12_PERF_BOUNDARY_PARTS];
	// Of noting the variables: the global ones, the local ones of [Present],
	// the ini params, and letting go of what the last pass noted of pools
	// and custom resources. And how many there were of each the last time.
	UINT64 snapshot[4];
	size_t snapshot_globals, snapshot_locals, snapshot_params, snapshot_pools, snapshot_resources;
	// With dx12_note_written_variables: writes of variables noted since the
	// boundaries, the times what they put back was compared with all the
	// variables as noted at a boundary, how many variables differed then,
	// and the frames that had more writes than are noted
	UINT64 written_noted, written_checked, written_differed, written_overflowed;
	// Variables the keys, presets and transitions wrote at the boundaries,
	// between [Present] and its post commands, and those of them that a
	// command only the pictures run wrote in [Present] as well, where the
	// write of the key stays
	UINT64 input_written, input_stayed;
	// Frames of the game whose first picture came later after their end than
	// a present is otherwise taken to be of the frame before it, and frames
	// that had no picture at all when the next ended, with commands of
	// [Present] left for one (dx12/PresentPass.cpp)
	UINT64 pictures_late, pictures_none;
	// By any thread, with InterlockedIncrement64: submissions of the game
	// with draws of mods that could not have the GPU wait for the D3D12
	// device, by why: vkQueueSubmit2, more than one VkSubmitInfo, and
	// timeline or D3D12 fence values of the game's own
	LONG64 submit2_unchained, submit_many, submit_valued;
	UINT64 transfers_waited, transfers_chained;
	UINT64 constants_bytes, storage_bytes, uploaded_bytes;
	// Commands of command lists run, whatever for
	UINT64 commands;
	// The command lists run from outside of any other: how many, and the time
	// in them and the commands run in them by whether the frame was one that
	// CommandListPerfKinds has timed ([1]) or not ([0]), which tells what the
	// timing takes for a command. Of the draws the engine was run for alone:
	// how many lists, and the time in them, the rest of DX12_PERF_DRAWS being
	// what a draw takes outside of any command.
	UINT64 lists, list_ticks[2], list_commands[2];
	UINT64 draw_lists, draw_list_ticks;
	// Of the draws the engine was run for: why they were stopped for, by
	// SlowReason of vk/VkDrawPath.cpp, those no mod skipped or drew anything
	// for, and the time in the command lists before and after the draw
	UINT64 slow[4], idle_draws, before_draw_ticks, after_draw_ticks;
	// Of that time, by TimedPart of vk/VkDrawPath.cpp: telling the engine
	// what the game has bound, bringing what a mod draws with to the game's
	// device, and recording its draws
	UINT64 timed[3], timed_count[3];
	// By any thread, with InterlockedAdd64: draws of the game seen, those of
	// them with a pipeline no mod is for, and the time in the driver's
	// vkQueuePresentKHR
	LONG64 game_draws, unwanted_draws, game_present_ticks;
	// By the threads that destroy what was left for when the lock is let go
	// of (dx12_shim_doomed), with InterlockedAdd64: the objects of the game's
	// device and the references to objects of the D3D12 device among them, the
	// bytes of memory of the game's device and of those the ones of textures
	// the D3D12 device has, the times a thread had any to destroy, and how
	// long that took in all and at the longest
	LONG64 doomed_objects, doomed_references, doomed_bytes, doomed_shared_bytes, doomed_turns, doomed_ticks, doomed_longest;
};
extern Dx12Perf dx12_perf;
// The name of the first variable that differed, for written_differed
extern char dx12_perf_differed[160];

// With the lock held from before it is made until after it is gone
struct Dx12PerfScope {
	const Dx12PerfPart part;
	const UINT64 start;

	Dx12PerfScope(Dx12PerfPart part) : part(part), start(__rdtsc()) {}
	~Dx12PerfScope()
	{
		dx12_perf.ticks[part] += __rdtsc() - start;
		dx12_perf.count[part]++;
	}
};

// A line in vk_perf.txt
void Dx12PerfNote(const char *format, ...);
