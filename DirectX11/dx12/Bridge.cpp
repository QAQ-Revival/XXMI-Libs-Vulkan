#include "../vk/shim/VkShimBridge.h"
#include "Bridge.h"

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>
#include <psapi.h>

#include "DeviceRemoved.h"
#include "Dx12CommandList.h"
#include "Dx12CommandQueue.h"
#include "Dx12Device.h"
#include "Dx12GpuTiming.h"
#include "DrawPath.h"
#include "ShimContext.h"
#include "ShimDevice.h"
#include "ShimPipeline.h"
#include "HashDump.h"
#include "MergeCheck.h"
#include "PipelineRegistry.h"
#include "PresentPass.h"
#include "PresentTimeline.h"
#include "FrameDriver.h"
#include "ResourceTracker.h"

#include "util.h"
#include "version.h"

#include "../globals.h"
#include "../CommandList.h"
#include "../ResourceLoading.h"
#include "../HackerContext.h"
#include "../HackerDevice.h"
#include "../IniHandler.h"
#include "../profiling.h"
#include "../vk/VkCommon.h"
#include "../vk/VkDrawPath.h"
#include "../vk/VkHooks.h"

Dx12Shim *dx12_shim;
std::atomic<bool> dx12_unloading;
std::atomic<bool> dx12_d3d11_presented;

// dx12_shim for Dx12IsD3D11Game, which is called without the shim's lock
static std::atomic<bool> shim_created;
static bool reload_host_resources;

bool Dx12IsD3D11Game()
{
	return dx12_d3d11_presented && !shim_created;
}
UINT dx12_shim_epoch = 1;
UINT dx12_shim_view_increment;

static Dx12Shim shim;

// The mods of a game that draws with Vulkan are for the engine on the D3D12
// device its frames are presented through, and for no D3D11 device that
// presents in the process as well: not after that engine is set up, and not
// before it is either, or the configuration would be read for the D3D11
// device and its shaders made there. The context of that engine is set before
// the first commands it runs, [Constants], which come before the engine is done
// being set up (shim_created).
bool Dx12ModsBelongElsewhere(const HackerContext *context)
{
	if (!vk_mods_active)
		return false;
	return !dx12_shim || context != shim.hacker_context;
}

// A D3D11 swap chain presenting used to make this a D3D11 game at once, for
// good, when it came before the engine was set up: the mods of the Vulkan
// device went off and no D3D12 device was wrapped any more. The game is not
// the only one to present with D3D11, though. What its SDK shows in a web view
// does, and so may a driver. So while a Vulkan device has mods on, it is given
// time to show a frame, and once it has, the game draws with Vulkan whatever
// presents with D3D11. Only if it shows none is the game taken to be one that
// presents with D3D11 and has a Vulkan device for something else.
void Dx12D3D11Presents()
{
	const ULONGLONG GIVEN_MS = 30000;
	static std::atomic<ULONGLONG> first;
	static std::atomic<bool> noted;
	ULONGLONG now, since = 0;

	if (dx12_d3d11_presented.load(std::memory_order_relaxed))
		return;
	if (vk_mods_active) {
		if (shim_created)
			return;
		now = GetTickCount64();
		if (first.compare_exchange_strong(since, now))
			since = now;
		if (vk_frame > 1) {
			if (now - since > GIVEN_MS && !noted.exchange(true))
				Dx12EventNote("*** The Vulkan device shows frames, a D3D11 swap chain presents, and no D3D12 swap chain has presented in %llu s: "
					"there is no device for the mods to run on. Check the driver's Vulkan/OpenGL present method",
					(now - since) / 1000);
			return;
		}
		if (now - since < GIVEN_MS)
			return;
	}
	if (!dx12_d3d11_presented.exchange(true))
		VkDisableModsForD3D11();
}

struct Allocator {
	ID3D12CommandAllocator *allocator;
	// Of the last submission recorded with it
	UINT64 fence;
};

static std::vector<Allocator> allocators;
static size_t current_allocator;
static ID3D12GraphicsCommandList *shim_list;
static bool list_open;
// Read without the lock by Dx12ShimFlush
static volatile bool list_used;
// Of transitions, recorded to the list in one call before whatever is recorded
// next (Dx12ShimList), or before it is closed
static std::vector<D3D12_RESOURCE_BARRIER> pending_barriers;

static void add_barrier(const D3D12_RESOURCE_BARRIER &barrier);

static ID3D12Resource* barrier_resource(const D3D12_RESOURCE_BARRIER &barrier)
{
	return barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ? barrier.UAV.pResource : barrier.Transition.pResource;
}

// See Dx12ShimEarlyList
static ID3D12GraphicsCommandList *early_list;
static std::vector<Allocator> early_allocators;
static size_t current_early_allocator;
static bool early_open;
static void (*before_submit)();

static ID3D12Fence *fence;
static UINT64 fence_signalled;
static UINT64 last_shim_signal;
static HANDLE fence_event;
// Mods are off after the first, so there are few
static std::vector<UINT64> discarded;

struct Retired {
	IUnknown *object;
	UINT64 fence;
};
static std::deque<Retired> retired;

// What the lists executed on another queue than ours pinned is held until a
// fence of our own that queue signals says they are done with it
struct ForeignQueue {
	ID3D12CommandQueue *queue;
	ID3D12Fence *fence = nullptr;
	UINT64 signalled = 0;
	std::atomic<bool> gone{false};
	bool owns_queue = false;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> retry_queue;
	ULONGLONG retry_signal_after = 0;
	std::vector<IUnknown*> unsignalled;
	std::deque<Retired> retired;
	// Not referenced, each is in retired with the same value: what its
	// lists use of our resources until it is done with them, see game_uses
	std::deque<Retired> uses;
	// The value of our own fence it was last made to wait for
	UINT64 waited = 0;
	// Whether the queue is unordered, the frame until which
	// it stays one at least, for how many frames it was made one the last
	// time, and the frame it stopped being one, see UNORDERED_FRAMES
	bool unordered = false;
	UINT unordered_until = 0;
	UINT unordered_frames = 0;
	UINT ordered_since = 0;
};
static std::vector<ForeignQueue*> foreign_queues;
static ForeignQueue* foreign_queue(ID3D12CommandQueue *queue);
static SRWLOCK unordered_queues_lock = SRWLOCK_INIT;
static std::unordered_map<ID3D12CommandQueue*, ForeignQueue*> unordered_queues;
static std::atomic<bool> have_unordered_queues{false};
static void release_retired();
static bool reclaim_foreign_pins(ForeignQueue *foreign);

static std::vector<ShimResource*> touched;

// How many unexecuted lists of the game use each D3D12 resource of ours,
// counting only what Dx12ShimUseOnGameList pinned. An execution on another
// queue than ours counts too until that queue is done with it: what we write
// after handing it the list is not after it for the GPU.
struct GameUses {
	UINT pending;
	UINT foreign;
	bool written;
};
static std::unordered_map<IUnknown*, GameUses> game_uses;

// With the lock held
static void end_game_use(IUnknown *object, UINT GameUses::*kind)
{
	auto found = game_uses.find(object);

	if (found == game_uses.end() || !(found->second.*kind))
		return;
	--(found->second.*kind);
	if (!found->second.pending && !found->second.foreign)
		game_uses.erase(found);
}

static void end_game_uses(const std::vector<IUnknown*> *pins, UINT GameUses::*kind)
{
	for (IUnknown *object : *pins)
		end_game_use(object, kind);
}

static bool game_list_uses(IUnknown *object, const Dx12GraphicsCommandList *list = nullptr)
{
	auto found = game_uses.find(object);
	if (found == game_uses.end())
		return false;
	if (found->second.pending && (!list || list->mExecuted
	    || found->second.pending > std::count(list->mPins.begin(), list->mPins.end(), object)))
		return true;
	if (!found->second.foreign)
		return false;
	for (ForeignQueue *foreign : foreign_queues) {
		if (!foreign->uses.empty())
			reclaim_foreign_pins(foreign);
	}
	found = game_uses.find(object);
	return found != game_uses.end() && found->second.foreign;
}

static bool pending_game_write(IUnknown *object, const Dx12GraphicsCommandList *list = nullptr)
{
	auto found = game_uses.find(object);
	return found != game_uses.end() && found->second.written && game_list_uses(object, list);
}

static CRITICAL_SECTION shim_lock;
static INIT_ONCE shim_lock_once = INIT_ONCE_STATIC_INIT;
const char *volatile dx12_shim_doing;
volatile ULONGLONG dx12_shim_doing_since;
const wchar_t *volatile dx12_shim_list;
volatile ULONGLONG dx12_shim_list_since;
// Counts the times the texts dx12_shim_list was of have gone
static volatile LONG shim_list_forgotten;
Dx12Perf dx12_perf;
char dx12_perf_differed[160];
// The time stamp counter when the lock was last taken by a thread that did not
// have it
static UINT64 shim_lock_taken;

static BOOL CALLBACK init_shim_lock(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
	// Held for a draw of the game at a time by the threads recording its
	// command lists, which is short enough to wait out without sleeping
	InitializeCriticalSectionAndSpinCount(&shim_lock, 4000);
	return TRUE;
}

// Threads blocked on the lock, see wait_for_value
static volatile LONG shim_lock_waiters;
// And which: the last of them, each from when it began to wait until it had
// the lock, for the lines of a game that stops presenting (note_stall)
const unsigned LOCK_WAITERS_NOTED = 8;
static volatile LONG shim_lock_waiting[LOCK_WAITERS_NOTED];
static volatile LONG shim_lock_waited;

Dx12LockAcquisition Dx12ShimLock()
{
	InitOnceExecuteOnce(&shim_lock_once, init_shim_lock, NULL, NULL);
	auto acquisition = Dx12LockAcquisition::Immediate;
	// Only a contended lock is worth the cost of timing it:
	if (!TryEnterCriticalSection(&shim_lock)) {
		acquisition = Dx12LockAcquisition::Contended;
		const UINT64 start = __rdtsc();
		const LONG thread = (LONG)GetCurrentThreadId();
		volatile LONG *waiting = &shim_lock_waiting[(ULONG)InterlockedIncrement(&shim_lock_waited) % LOCK_WAITERS_NOTED];

		InterlockedIncrement(&shim_lock_waiters);
		*waiting = thread;
		if (Profiling::Spike::threshold) {
			Profiling::Spike::Scope spike(Profiling::Spike::LOCK_WAIT, L"the D3D12 shim's");
			EnterCriticalSection(&shim_lock);
		} else {
			EnterCriticalSection(&shim_lock);
		}
		// Unless another thread has the place by now
		InterlockedCompareExchange(waiting, 0, thread);
		InterlockedDecrement(&shim_lock_waiters);
		dx12_perf.ticks[DX12_PERF_LOCK_WAIT] += __rdtsc() - start;
		dx12_perf.count[DX12_PERF_LOCK_WAIT]++;
	}
	if (shim_lock.RecursionCount == 1) {
		shim_lock_taken = __rdtsc();
		// See Dx12ShimDoing
		dx12_shim_doing = NULL;
	}
	return acquisition;
}

// See dx12_shim_doomed
bool dx12_shim_doomed;
static std::vector<IUnknown*> doomed_references;
static Dx12ReleaseQueue *release_queue;

// With the lock held: lets go of a reference that was kept until the GPU was
// done with the object. The last one destroys the object, in the driver, which
// is left for when the lock has been let go of.
static void release_kept(IUnknown *object)
{
	// Another thread can drop the other reference between a refcount probe
	// and Release. With a worker, hand it the actual reference unconditionally.
	if (!release_queue) {
		object->AddRef();
		if (object->Release() > 1) {
			object->Release();
			return;
		}
	}
	doomed_references.push_back(object);
	dx12_shim_doomed = true;
}

// A thread that is destroying what was left for when the lock is let go of,
// and since when by GetTickCount64: the lock is no longer what tells where it
// is if it never comes back from that (note_stall). The last to start, of
// more than one.
static volatile LONG destroying_thread;
static volatile ULONGLONG destroying_since;

struct ReleaseBatch {
	VkModsDoomed *vulkan;
	std::vector<IUnknown*> references;
};

static ReleaseBatch take_releases()
{
	ReleaseBatch batch = { VkModsTakeDoomed() };
	batch.references.swap(doomed_references);
	dx12_shim_doomed = false;
	return batch;
}

static void destroy_batch(const ReleaseBatch &batch)
{
	const LONG thread = (LONG)GetCurrentThreadId();
	UINT64 took = __rdtsc();
	destroying_since = GetTickCount64();
	destroying_thread = thread;
	VkModsDestroyDoomed(batch.vulkan);
	for (IUnknown *object : batch.references)
		object->Release();
	InterlockedCompareExchange(&destroying_thread, 0, thread);
	took = __rdtsc() - took;

	InterlockedAdd64(&dx12_perf.doomed_references, (LONG64)batch.references.size());
	InterlockedIncrement64(&dx12_perf.doomed_turns);
	InterlockedAdd64(&dx12_perf.doomed_ticks, (LONG64)took);
	for (LONG64 longest = dx12_perf.doomed_longest; (LONG64)took > longest; longest = dx12_perf.doomed_longest)
		InterlockedCompareExchange64(&dx12_perf.doomed_longest, (LONG64)took, longest);
}

// Enqueue in retirement order, before releasing the shim lock. In particular
// a later batch can free the memory of an image in an earlier one. Neither
// lock is held by the worker during driver calls. One outstanding work item
// also keeps a slow vkFreeMemory from tying up more and more pool threads.
struct Dx12ReleaseQueue {
	PTP_WORK work;
	HMODULE module;
	std::mutex lock;
	std::deque<ReleaseBatch> batches;
	bool scheduled = false;

	void push(ReleaseBatch batch)
	{
		std::lock_guard guard(lock);
		batches.push_back(std::move(batch));
		if (!scheduled) {
			scheduled = true;
			SubmitThreadpoolWork(work);
		}
	}

	static void CALLBACK run(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK)
	{
		auto &queue = *static_cast<Dx12ReleaseQueue*>(context);
		for (;;) {
			ReleaseBatch batch;
			{
				std::lock_guard guard(queue.lock);
				if (queue.batches.empty()) {
					queue.scheduled = false;
					return;
				}
				batch = std::move(queue.batches.front());
				queue.batches.pop_front();
			}
			destroy_batch(batch);
		}
	}
};

bool Dx12StartReleaseQueue()
{
	auto *queue = new Dx12ReleaseQueue;
	queue->work = CreateThreadpoolWork(Dx12ReleaseQueue::run, queue, NULL);
	if (!queue->work || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			(LPCWSTR)&Dx12ReleaseQueue::run, &queue->module)) {
		if (queue->work)
			CloseThreadpoolWork(queue->work);
		delete queue;
		return false;
	}
	release_queue = queue;
	return true;
}

Dx12ReleaseQueue *Dx12DetachReleaseQueue()
{
	Dx12ReleaseQueue *queue = release_queue;
	if (dx12_shim_doomed)
		queue->push(take_releases());
	release_queue = NULL;
	return queue;
}

void Dx12DrainReleaseQueue(Dx12ReleaseQueue *queue)
{
	if (!queue)
		return;
	WaitForThreadpoolWorkCallbacks(queue->work, FALSE);
	CloseThreadpoolWork(queue->work);
	FreeLibrary(queue->module);
	delete queue;
}

void Dx12ShimUnlock()
{
	if (shim_lock.RecursionCount == 1) {
		dx12_perf.ticks[DX12_PERF_LOCK_HELD] += __rdtsc() - shim_lock_taken;
		dx12_perf.count[DX12_PERF_LOCK_HELD]++;
		// See Dx12ShimDoing
		dx12_shim_doing = NULL;
		if (dx12_shim_doomed) {
			ReleaseBatch batch = take_releases();
			if (release_queue) {
				release_queue->push(std::move(batch));
			} else {
				LeaveCriticalSection(&shim_lock);
				destroy_batch(batch);
				return;
			}
		}
	}
	LeaveCriticalSection(&shim_lock);
}

bool Dx12ShimLockHeld()
{
	return shim_lock.OwningThread == (HANDLE)(ULONG_PTR)GetCurrentThreadId();
}

void Dx12ShimListForgotten()
{
	dx12_shim_list = NULL;
	InterlockedIncrement(&shim_list_forgotten);
}

void Dx12ShimNotImplemented(const char *method, bool *reported)
{
	if (*reported)
		return;
	*reported = true;
	if (ShimNative())
		VkLogInfo("*** %s is not implemented on the native Vulkan shim\n", method);
	else
		Dx12LogInfo("*** %s is not implemented on D3D12\n", method);
}

void Dx12LogCloseFailure(ID3D12GraphicsCommandList *list, HRESULT hr)
{
	static std::atomic<unsigned> logged;
	wchar_t name[128] = {};
	UINT size = sizeof(name) - sizeof(wchar_t);

	if (SUCCEEDED(hr) || logged++ >= 100)
		return;
	list->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name);
	Dx12DumpNote("*** Command list %p '%S' failed to close: 0x%x, executing it removes the device\n", list, name, hr);
}

static void log_debug_message(D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, const char *description)
{
	static const char *const severities[] = { "corruption", "error", "warning", "info", "message" };
	static SRWLOCK lock = SRWLOCK_INIT;
	static unsigned logged;
	static std::unordered_map<int, unsigned> noted;
	char line[2048];
	bool wanted;

	// A warning repeated every frame would fill the disk, and one kind of
	// them is not to keep the others out. Errors are all kept: the one that
	// removes the device may be of a kind seen many times before it.
	AcquireSRWLockExclusive(&lock);
	if (severity <= D3D12_MESSAGE_SEVERITY_ERROR)
		wanted = true;
	else if (severity == D3D12_MESSAGE_SEVERITY_WARNING)
		wanted = noted[id]++ < 8;
	else
		wanted = logged++ < 1000;
	ReleaseSRWLockExclusive(&lock);
	if (!wanted)
		return;

	if (severity > D3D12_MESSAGE_SEVERITY_WARNING) {
		Dx12LogInfo("debug layer %s %d: %s\n", severities[min(severity, 4)], id, description);
		return;
	}
	if (_snprintf_s(line, _TRUNCATE, "*** debug layer %s %d: %s\n", severities[min(severity, 4)], id, description) < 0)
		line[sizeof(line) - 2] = '\n';
	Dx12LogInfo("%s", line);
	// The log may be off where the report is on. The thread may be one
	// writing the report, which takes the call to the debug layer.
	Dx12DumpReportLineIfFree(line);
}

static void __stdcall debug_message_callback(D3D12_MESSAGE_CATEGORY category, D3D12_MESSAGE_SEVERITY severity,
		D3D12_MESSAGE_ID id, LPCSTR description, void *context)
{
	log_debug_message(severity, id, description);
}

void Dx12LogDebugMessages()
{
	static bool said, callback;
	ID3D12InfoQueue *queue;
	ID3D12InfoQueue1 *queue1;
	D3D12_MESSAGE *message;
	std::vector<BYTE> storage;
	UINT64 count, i;
	SIZE_T length;
	DWORD cookie;

	if (!G->dx12_debug_layer)
		return;
	if (FAILED(shim.device->QueryInterface(IID_PPV_ARGS(&queue)))) {
		if (!said)
			Dx12DumpNote("*** dx12_debug_layer: the device has no debug layer, which comes with the Graphics Tools optional feature of Windows\n");
		said = true;
		return;
	}

	count = queue->GetNumStoredMessages();
	if (!said) {
		said = true;
		// What the queue holds from before is still taken from it below
		if (SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&queue1)))) {
			callback = SUCCEEDED(queue1->RegisterMessageCallback(debug_message_callback,
					D3D12_MESSAGE_CALLBACK_FLAG_NONE, NULL, &cookie));
			queue1->Release();
		}
		Dx12DumpNote("dx12_debug_layer: the debug layer is on, its errors and warnings follow %s\n",
				callback ? "as each call is made" : "at each present");
	} else if (callback) {
		count = 0;
	}

	for (i = 0; i < count; i++) {
		length = 0;
		queue->GetMessage(i, NULL, &length);
		storage.resize(length);
		message = (D3D12_MESSAGE*)storage.data();
		if (SUCCEEDED(queue->GetMessage(i, message, &length)))
			log_debug_message(message->Severity, message->ID, message->pDescription);
	}
	queue->ClearStoredMessages();
	queue->Release();
}

// -----------------------------------------------------------------------------
// Upload memory

const UINT64 UPLOAD_PAGE_SIZE = 4 << 20;
// Pages the GPU is still reading are kept whatever their number, as letting
// go of them frees nothing until it is done. Of those it is done with, the
// ones beyond UPLOAD_PAGES_KEPT go once unused for UPLOAD_PAGE_IDLE_MS, so a
// frame uploading more than the kept pages hold takes the pages of the frames
// before it instead of making new ones.
const size_t UPLOAD_PAGES_KEPT = 8;
const ULONGLONG UPLOAD_PAGE_IDLE_MS = 1000;

struct UploadPage {
	ID3D12Resource *buffer;
	BYTE *cpu;
	UINT64 va;
	UINT64 used;
	UINT64 fence;
	// Of a big one, see upload_big_idle, and when it was last retired
	UINT64 capacity;
	ULONGLONG retired_time;
};
static std::vector<UploadPage> upload_active;
static std::vector<UploadPage> upload_idle;
// Large uploads share page tails within a submission. Keep completed pages
// for bursts of characters switched in a menu: creating an upload buffer
// can block on residency for tens of milliseconds.
const UINT64 UPLOAD_BIG_KEPT = 512 << 20;
const ULONGLONG UPLOAD_BIG_IDLE_MS = 15000;
// Big ones are this much apart in size: rounding up to powers of two made
// 128 MB of a 100 MB texture
const UINT64 UPLOAD_BIG_STEP = 16 << 20;
static std::vector<UploadPage> upload_big_active;
static std::vector<UploadPage> upload_big_idle;
static UINT64 upload_big_idle_bytes;
static std::atomic<bool> upload_not_zeroed_refused;

// not_zeroed only for a buffer whose every byte the GPU reads is written
// first, which the copies out of a big upload buffer are
static bool create_upload_buffer(UINT64 size, UploadPage *page, bool not_zeroed = false)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	D3D12_RANGE no_read = {};
	HRESULT hr = E_FAIL;

	heap.Type = D3D12_HEAP_TYPE_UPLOAD;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	*page = {};
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_UPLOAD_PAGE, L"upload page", size);
	spike.add_bytes(size);

	// Saves the clearing of the memory. Windows before 10 2004 refuses the
	// flag.
	if (not_zeroed && !upload_not_zeroed_refused.load(std::memory_order_relaxed)) {
		hr = shim.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&page->buffer));
		if (FAILED(hr))
			upload_not_zeroed_refused.store(true, std::memory_order_relaxed);
	}
	if (FAILED(hr) && FAILED(shim.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&page->buffer)))) {
		static unsigned noted;
		Dx12LogInfo("*** Failed to create a %llu byte upload buffer\n", size);
		if (noted < 5) {
			noted++;
			Dx12EventNote("*** No memory for a %llu MB upload buffer of the mods: what was to be written waits for the next use of its resource",
				size >> 20);
		}
		return false;
	}
	if (FAILED(page->buffer->Map(0, &no_read, (void**)&page->cpu))) {
		page->buffer->Release();
		return false;
	}
	page->va = page->buffer->GetGPUVirtualAddress();
	return true;
}

BYTE* Dx12ShimUpload(UINT64 size, UINT64 alignment, ID3D12Resource **buffer, UINT64 *offset, UINT64 *va)
{
	const bool big = size > UPLOAD_PAGE_SIZE / 4;
	auto &active = big ? upload_big_active : upload_active;
	auto &idle = big ? upload_big_idle : upload_idle;
	UploadPage *page = nullptr;
	UINT64 start = 0;

	for (auto it = active.rbegin(); it != active.rend(); ++it) {
		const UINT64 aligned = (it->used + alignment - 1) & ~(alignment - 1);
		if (aligned <= it->capacity && size <= it->capacity - aligned) {
			page = &*it;
			start = aligned;
			break;
		}
		if (!big)
			break;
	}

	if (!page) {
		const UINT64 completed = fence->GetCompletedValue();
		auto best = idle.end();
		for (auto it = idle.begin(); it != idle.end(); ++it) {
			if (it->fence <= completed && it->capacity >= size
					&& (best == idle.end() || it->capacity < best->capacity)) {
				best = it;
				if (!big || it->capacity == size)
					break;
			}
		}
		if (best != idle.end()) {
			if (big)
				upload_big_idle_bytes -= best->capacity;
			active.push_back(*best);
			idle.erase(best);
		} else {
			UINT64 capacity = UPLOAD_PAGE_SIZE;
			while (capacity < size && capacity < UPLOAD_BIG_STEP)
				capacity *= 2;
			if (capacity < size)
				capacity = (size + UPLOAD_BIG_STEP - 1) / UPLOAD_BIG_STEP * UPLOAD_BIG_STEP;
			UploadPage fresh;
			if (!create_upload_buffer(capacity, &fresh, big))
				return NULL;
			fresh.capacity = capacity;
			active.push_back(fresh);
			if (!big)
				InterlockedIncrement64(&dx12_stats.upload_pages_created);
		}
		page = &active.back();
	}

	page->used = start + size;
	if (buffer)
		*buffer = page->buffer;
	if (offset)
		*offset = start;
	if (va)
		*va = page->va + start;
	return page->cpu + start;
}

// Also called at every present, as nothing may be submitted for a while
static void release_idle_upload_buffers(UINT64 completed, ULONGLONG now)
{
	// Over UPLOAD_BIG_KEPT, the oldest go first
	for (size_t i = 0; i < upload_big_idle.size(); ) {
		UploadPage &page = upload_big_idle[i];
		if (page.fence > completed || (upload_big_idle_bytes <= UPLOAD_BIG_KEPT
				&& now - page.retired_time < UPLOAD_BIG_IDLE_MS)) {
			i++;
			continue;
		}
		upload_big_idle_bytes -= page.capacity;
		page.buffer->Release();
		upload_big_idle.erase(upload_big_idle.begin() + i);
	}
}

// At every submission, and at present for when none follows a burst of uploads
static void release_idle_upload_pages(UINT64 completed, ULONGLONG now)
{
	size_t i, done;

	if (upload_idle.size() <= UPLOAD_PAGES_KEPT)
		return;
	done = (size_t)std::count_if(upload_idle.begin(), upload_idle.end(), [=](const UploadPage &page) { return page.fence <= completed; });
	for (i = upload_idle.size(); i-- > 0 && done > UPLOAD_PAGES_KEPT;) {
		if (upload_idle[i].fence > completed || now - upload_idle[i].retired_time < UPLOAD_PAGE_IDLE_MS)
			continue;
		upload_idle[i].buffer->Release();
		upload_idle.erase(upload_idle.begin() + i);
		done--;
		InterlockedIncrement64(&dx12_stats.upload_pages_released);
	}
}

static void retire_upload_pages()
{
	UINT64 completed = fence->GetCompletedValue();
	ULONGLONG now = GetTickCount64();
	size_t i, keep = 0;

	// Keep filling the last page where this submission left off, or every
	// submission with something small to upload would take a page of its
	// own. It gets the fence value of the last submission that used it
	// when it is retired.
	if (!upload_active.empty() && upload_active.back().used < UPLOAD_PAGE_SIZE)
		keep = 1;

	for (i = 0; i + keep < upload_active.size(); i++) {
		upload_active[i].fence = fence_signalled;
		upload_active[i].retired_time = now;
		upload_idle.push_back(upload_active[i]);
	}
	upload_active.erase(upload_active.begin(), upload_active.end() - keep);

	for (UploadPage &page : upload_big_active) {
		page.fence = fence_signalled;
		page.retired_time = now;
		upload_big_idle.push_back(page);
		upload_big_idle_bytes += page.capacity;
	}
	upload_big_active.clear();
	release_idle_upload_buffers(completed, now);
	release_idle_upload_pages(completed, now);
}

// -----------------------------------------------------------------------------
// Descriptors shaders can use

const UINT VIEW_PAGE_SIZE = 4096;
const UINT SAMPLER_PAGE_SIZE = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;

struct DescriptorPage {
	ID3D12DescriptorHeap *heap;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu;
	UINT used;
	UINT64 fence;
};

struct DescriptorPages {
	D3D12_DESCRIPTOR_HEAP_TYPE type;
	UINT size;
	UINT increment;
	// heap is NULL until the first allocation
	DescriptorPage current;
	std::vector<DescriptorPage> idle;
	UINT64 generation;
};
static DescriptorPages view_pages = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, VIEW_PAGE_SIZE };
static DescriptorPages sampler_pages = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SAMPLER_PAGE_SIZE };

using SamplerTableKey = std::pair<UINT, std::array<SIZE_T, SHIM_SAMPLER_SLOTS>>;
static std::map<SamplerTableKey, UINT> sampler_tables;
static ID3D12DescriptorHeap *bound_view_heap;
static ID3D12DescriptorHeap *bound_sampler_heap;
static ID3D12RootSignature *bound_compute_signature;
static ID3D12PipelineState *bound_pipeline;

static bool next_descriptor_page(DescriptorPages *pages)
{
	UINT64 completed = fence->GetCompletedValue();
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	DescriptorPage page = {};
	size_t i;

	pages->generation++;

	if (pages->current.heap) {
		pages->current.fence = Dx12ShimPendingFence();
		pages->idle.push_back(pages->current);
		pages->current = {};
	}

	for (i = 0; i < pages->idle.size(); i++) {
		if (pages->idle[i].fence <= completed) {
			pages->current = pages->idle[i];
			pages->current.used = 0;
			pages->idle.erase(pages->idle.begin() + i);
			return true;
		}
	}

	desc.Type = pages->type;
	desc.NumDescriptors = pages->size;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(shim.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&page.heap)))) {
		Dx12LogInfo("*** Failed to create a shader visible descriptor heap of type %d\n", pages->type);
		return false;
	}
	page.cpu = page.heap->GetCPUDescriptorHandleForHeapStart();
	page.gpu = page.heap->GetGPUDescriptorHandleForHeapStart();
	pages->current = page;
	return true;
}

static bool reserve_descriptors(DescriptorPages *pages, UINT count)
{
	if (pages->current.heap && pages->current.used + count <= pages->size)
		return true;
	return count <= pages->size && next_descriptor_page(pages);
}

D3D12_CPU_DESCRIPTOR_HANDLE Dx12ShimAllocViews(UINT count, D3D12_GPU_DESCRIPTOR_HANDLE *gpu)
{
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = {};

	*gpu = {};
	if (!reserve_descriptors(&view_pages, count))
		return cpu;

	cpu.ptr = view_pages.current.cpu.ptr + (SIZE_T)view_pages.current.used * view_pages.increment;
	gpu->ptr = view_pages.current.gpu.ptr + (UINT64)view_pages.current.used * view_pages.increment;
	view_pages.current.used += count;
	return cpu;
}

UINT64 Dx12ShimViewHeapGeneration()
{
	return view_pages.generation;
}

bool Dx12ShimReserveSamplers(UINT count)
{
	ID3D12DescriptorHeap *heap = sampler_pages.current.heap;

	bool reserved = !count || reserve_descriptors(&sampler_pages, count);
	if (sampler_pages.current.heap != heap)
		sampler_tables.clear();
	return reserved;
}

D3D12_GPU_DESCRIPTOR_HANDLE Dx12ShimSamplerTable(const D3D12_CPU_DESCRIPTOR_HANDLE *samplers, UINT count)
{
	DescriptorPage *page = &sampler_pages.current;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu = {};
	SamplerTableKey key = {count, {}};
	UINT i, start;

	if (!page->heap || count > key.second.size() || page->used + count > sampler_pages.size)
		return gpu;

	for (i = 0; i < count; i++)
		key.second[i] = samplers[i].ptr;

	auto found = sampler_tables.find(key);
	if (found != sampler_tables.end()) {
		start = found->second;
	} else {
		start = page->used;
		page->used += count;
		cpu.ptr = page->cpu.ptr + (SIZE_T)start * sampler_pages.increment;
		shim.device->CopyDescriptors(1, &cpu, &count, count, samplers, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		sampler_tables.emplace(key, start);
	}

	gpu.ptr = page->gpu.ptr + (UINT64)start * sampler_pages.increment;
	return gpu;
}

void Dx12ShimBindHeaps()
{
	ID3D12DescriptorHeap *heaps[2];
	UINT count = 0;

	if (view_pages.current.heap == bound_view_heap && sampler_pages.current.heap == bound_sampler_heap)
		return;

	bound_view_heap = view_pages.current.heap;
	bound_sampler_heap = sampler_pages.current.heap;
	if (bound_view_heap)
		heaps[count++] = bound_view_heap;
	if (bound_sampler_heap)
		heaps[count++] = bound_sampler_heap;
	if (count)
		Dx12ShimList()->SetDescriptorHeaps(count, heaps);
}

// -----------------------------------------------------------------------------
// Descriptors of views and samplers

struct DescriptorPool {
	UINT chunk;
	UINT increment;
	std::vector<ID3D12DescriptorHeap*> heaps;
	std::vector<SIZE_T> free;
};
static DescriptorPool pools[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES] = { { 4096 }, { 256 }, { 256 }, { 64 } };

D3D12_CPU_DESCRIPTOR_HANDLE Dx12ShimAllocDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	DescriptorPool *pool = &pools[type];
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
	ID3D12DescriptorHeap *heap;
	SIZE_T start;
	UINT i;

	if (pool->free.empty()) {
		desc.Type = type;
		desc.NumDescriptors = pool->chunk;
		if (FAILED(shim.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) {
			Dx12LogInfo("*** Failed to create a descriptor heap of type %d\n", type);
			return handle;
		}
		pool->heaps.push_back(heap);
		start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
		for (i = pool->chunk; i-- > 0;)
			pool->free.push_back(start + (SIZE_T)i * pool->increment);
	}

	handle.ptr = pool->free.back();
	pool->free.pop_back();
	return handle;
}

void Dx12ShimFreeDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
	if (!handle.ptr)
		return;

	pools[type].free.push_back(handle.ptr);
	// The next sampler to get this descriptor must not be taken for the
	// one that had it
	if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
		sampler_tables.clear();
}

// -----------------------------------------------------------------------------
// Resource states

const D3D12_RESOURCE_STATES READ_STATES = D3D12_RESOURCE_STATE_GENERIC_READ
	| D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;

static bool read_only(D3D12_RESOURCE_STATES state)
{
	return state && !(state & ~READ_STATES);
}

bool ShimPrepareAccess(ShimResource *resource, bool write, bool overwrite, bool *retry)
{
	if (resource->write_pending && !ShimFlushWrite(resource)) {
		if (retry)
			*retry = true;
		return false;
	}
	// What is about to be written is in use by lists of the game that
	// were recorded before and will be executed after: they keep it as it
	// is, see Bridge.h
	if (!ShimNative() && write && !resource->foreign && game_list_uses(resource->resource)
	    && !ShimRenameResource(resource, !overwrite)) {
		if (retry)
			*retry = true;
		return false;
	}
	if (write)
		resource->version++;
	return true;
}

// The states D3D12 promotes a resource to out of the common state on its first
// use in an ExecuteCommandLists, without a barrier. Depth states are left out
// of both, and a texture without simultaneous access only goes to these.
const D3D12_RESOURCE_STATES BUFFER_PROMOTION_STATES = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
	| D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS
	| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
	| D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_DEST
	| D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
const D3D12_RESOURCE_STATES TEXTURE_PROMOTION_STATES = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
	| D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE;

static bool is_buffer(const ShimResource *resource)
{
	return resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
}

// Whether the barrier from before to state can be left to promotion: from the
// common state, or from read states promotion took the resource to, to more
// read states. Only for resources the end of the submission returns to the
// common state (touched), as the next one takes them to start there. Not for
// depth-stencil textures, which the D3D12 documentation says are never
// promoted.
static bool promotes(const ShimResource *resource, UINT index, D3D12_RESOURCE_STATES before,
		D3D12_RESOURCE_STATES state)
{
	if (index != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || resource->foreign
	    || resource->touched_epoch != dx12_shim_epoch)
		return false;
	if (!is_buffer(resource) && (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
		return false;
	if (state & ~(is_buffer(resource) ? BUFFER_PROMOTION_STATES : TEXTURE_PROMOTION_STATES))
		return false;
	return before == D3D12_RESOURCE_STATE_COMMON
		|| (resource->promoted && read_only(before) && read_only(state));
}

// Whether the resource is back in the common state once the GPU has executed
// the submission: a buffer whatever took it out of it, a texture only if
// promotion alone took it to read states
static bool decays(const ShimResource *resource)
{
	if (!resource->subresource_states.empty())
		return false;
	return is_buffer(resource) || (resource->promoted && read_only(resource->state));
}

static bool prepare_transition(ShimResource *resource, bool write, bool overwrite, bool *retry = nullptr,
		bool on_game_list = false)
{
	if (resource->present_queue && resource->present_queue != shim.queue)
		return false;
	// Outside the present pass the game may have the buffer in any state,
	// and nothing puts back what we leave it in before it is presented
	if (resource->present_queue && !Dx12ShimPresentBufferUsable(resource)) {
		static bool reported;
		if (!reported) {
			reported = true;
			Dx12LogInfo("*** On D3D12 only the [Present] command lists can use a swap chain buffer, and only the one being presented; other uses are ignored\n");
		}
		return false;
	}
	if (!resource->resource || !Dx12ShimUseResource(resource)
	    || (!resource->deferred_writes.empty() && !ShimApplyDeferredWrites(resource))) {
		if (retry)
			*retry = ShimNotReady(resource);
		return false;
	}
	// A shim command would execute before a game list that is still
	// recording its writes, even when both lists use the same queue.
	if (!on_game_list && !(write && overwrite) && pending_game_write(resource->resource)) {
		if (retry)
			*retry = true;
		return false;
	}

	if (!ShimPrepareAccess(resource, write, overwrite, retry))
		return false;

	if ((!resource->foreign || resource->present_queue) && resource->touched_epoch != dx12_shim_epoch) {
		resource->touched_epoch = dx12_shim_epoch;
		if (resource->present_queue)
			Dx12ShimDeferRelease(resource->resource);
		else
			touched.push_back(resource);
	}
	return true;
}

static void uav_barrier(ShimResource *resource)
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = resource->resource;
	add_barrier(barrier);
}

static bool transition_state(ShimResource *resource, UINT index, D3D12_RESOURCE_STATES &before,
		D3D12_RESOURCE_STATES state)
{
	D3D12_RESOURCE_BARRIER barrier = {};

	if (read_only(before) && read_only(state))
		state |= before;
	if (before == state)
		return state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	if (promotes(resource, index, before, state)) {
		resource->promoted = true;
		before = state;
		return false;
	}

	resource->promoted = false;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource->resource;
	barrier.Transition.Subresource = index;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = state;
	add_barrier(barrier);
	before = state;
	return false;
}

void Dx12ShimSetState(ShimResource *resource, D3D12_RESOURCE_STATES state)
{
	auto &states = resource->subresource_states;
	bool uav = false;
	if (states.empty()) {
		uav = transition_state(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, resource->state, state);
	} else {
		for (UINT i = 0; i < states.size(); i++)
			uav |= transition_state(resource, i, states[i], state);
		if (std::all_of(states.begin(), states.end(), [&](auto entry) { return entry == states.front(); })) {
			resource->state = states.front();
			states.clear();
		}
	}
	if (uav)
		uav_barrier(resource);
}

static UINT texture_plane_size(const ShimResource *resource)
{
	return resource->desc.MipLevels * ShimTextureArraySize(resource->desc);
}

static void split_states(ShimResource *resource, UINT count)
{
	if (resource->subresource_states.empty())
		resource->subresource_states.assign(count, resource->state);
}

bool Dx12ShimTransition(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	if (!prepare_transition(resource, !!(state & ~READ_STATES), overwrite))
		return false;
	Dx12ShimSetState(resource, state);
	return true;
}

bool Dx12ShimTransitionSubresource(ShimResource *resource, UINT subresource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	UINT count = texture_plane_size(resource) * ShimPlaneCount(resource);
	if (subresource >= count)
		return false;
	if (count == 1)
		return Dx12ShimTransition(resource, state, overwrite);
	if (!prepare_transition(resource, !!(state & ~READ_STATES), false))
		return false;
	split_states(resource, count);
	if (transition_state(resource, subresource, resource->subresource_states[subresource], state))
		uav_barrier(resource);
	return true;
}

static void transition_view(ShimResource *resource, const ShimView::Range &range, UINT planes, D3D12_RESOURCE_STATES state)
{
	UINT plane_size = texture_plane_size(resource);
	UINT plane_count = ShimPlaneCount(resource);
	if (range.mips * range.slices == plane_size && planes == (1u << plane_count) - 1) {
		Dx12ShimSetState(resource, state);
		return;
	}
	split_states(resource, plane_size * plane_count);
	bool uav = false;
	for (UINT plane = 0; plane < plane_count; plane++) {
		if (!(planes & (1u << plane)))
			continue;
		for (UINT slice = range.slice; slice < range.slice + range.slices; slice++) {
			for (UINT mip = range.mip; mip < range.mip + range.mips; mip++) {
				UINT index = plane * plane_size + slice * resource->desc.MipLevels + mip;
				uav |= transition_state(resource, index, resource->subresource_states[index], state);
			}
		}
	}
	if (uav)
		uav_barrier(resource);
}

bool Dx12ShimTransitionView(const ShimView *view, D3D12_RESOURCE_STATES state, UINT planes, bool *retry)
{
	ShimResource *resource = view->resource;
	planes &= view->range.planes;
	if (!planes || !view->range.mips || !view->range.slices)
		return false;
	if (!prepare_transition(resource, !!(state & ~READ_STATES), false, retry))
		return false;
	if (resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
		Dx12ShimSetState(resource, state);
	else
		transition_view(resource, view->range, planes, state);
	return true;
}

bool Dx12ShimTransitionDepthStencil(const ShimView *view)
{
	UINT writable = view->range.planes & ~view->read_only_planes;
	if (!view->read_only_planes)
		return Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	if (!writable)
		return Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_DEPTH_READ);
	if (!Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_DEPTH_WRITE, writable))
		return false;
	transition_view(view->resource, view->range, view->read_only_planes, D3D12_RESOURCE_STATE_DEPTH_READ);
	return true;
}

void Dx12ShimForgetResource(ShimResource *resource)
{
	size_t i;

	for (i = 0; i < touched.size(); i++) {
		if (touched[i] == resource) {
			touched.erase(touched.begin() + i);
			return;
		}
	}
}

// -----------------------------------------------------------------------------
// Residency

// Smaller resources are not worth the time it takes to make them resident
const UINT64 EVICTED_BYTES_MIN = 1 << 20;
const ULONGLONG EVICT_INTERVAL_MS = 1000;

static std::vector<ShimResource*> residents;
// GetTickCount64 at the last present, for Dx12ShimUseResource
static ULONGLONG present_time;
static ULONGLONG evicted_time;
// Counts the presents, and the one after which making a resource resident
// again last failed
static UINT presents = 1, failed_present;

// For vk_perf.txt: how many resources were made for mods and let go of
static LONG resources_made, resources_gone;
static LONG64 resources_made_bytes, resources_gone_bytes;

void Dx12ShimTrackResidency(ShimResource *resource, bool tracked)
{
	if (ShimNative())
		return;
	if (tracked) {
		resource->residency_index = residents.size();
		resource->used_time = present_time;
		residents.push_back(resource);
		resources_made++;
		resources_made_bytes += resource->allocated;
		return;
	}

	resources_gone++;
	resources_gone_bytes += resource->allocated;
	residents.back()->residency_index = resource->residency_index;
	residents[resource->residency_index] = residents.back();
	residents.pop_back();
	if (resource->evicted) {
		resource->evicted = false;
		dx12_memory.evicted--;
		dx12_memory.evicted_bytes -= resource->allocated;
	}
}

bool Dx12ShimProcessMemory(DXGI_QUERY_VIDEO_MEMORY_INFO *info)
{
	if (ShimNative())
		return false;
	static IDXGIAdapter3 *adapter;
	static bool failed;
	IDXGIFactory4 *factory;

	if (!adapter && !failed) {
		failed = true;
		if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
			failed = FAILED(factory->EnumAdapterByLuid(shim.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)));
			factory->Release();
		}
	}
	return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, info));
}

// What the process has committed that is its own. A resource of the D3D12
// device that was evicted is kept by Windows in memory of the system.
static UINT64 process_private_bytes()
{
	PROCESS_MEMORY_COUNTERS_EX counters = { sizeof(counters) };

	return GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&counters, sizeof(counters))
		? counters.PrivateUsage : 0;
}

static void describe_resource(char *text, size_t size, const ShimResource *resource)
{
	if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		sprintf_s(text, size, "a buffer of the mods, %llu bytes%s", resource->desc.Width,
			resource->evicted ? ", evicted" : "");
	else
		sprintf_s(text, size, "a texture of the mods, %llu x %u, %u mips, format %d%s", resource->desc.Width,
			resource->desc.Height, resource->desc.MipLevels, resource->desc.Format,
			resource->evicted ? ", evicted" : "");
}

static bool buffer_at(ID3D12Resource *buffer, UINT64 va)
{
	UINT64 start = buffer->GetGPUVirtualAddress();

	return start && va >= start && va < start + buffer->GetDesc().Width;
}

void Dx12ShimNoteFault(UINT64 va, const std::vector<const void*> &objects, void (*note)(const char *format, ...))
{
	const std::vector<UploadPage> *pages[] = { &upload_active, &upload_idle, &upload_big_active, &upload_big_idle };
	char text[256];
	UINT found = 0;
	bool locked = false;

	// Called on a thread of its own once the device is gone. Whoever has
	// the lock may be waiting for the GPU, which the removal ends.
	InitOnceExecuteOnce(&shim_lock_once, init_shim_lock, NULL, NULL);
	for (int waited = 0; waited < 2000 && !(locked = TryEnterCriticalSection(&shim_lock)); waited += 10)
		Sleep(10);
	if (!locked) {
		note("    what of the mods is there is not known: the lock of the D3D12 shim stayed taken\n");
		return;
	}

	for (const ShimResource *resource : residents) {
		if (!resource->resource)
			continue;
		if (std::find(objects.begin(), objects.end(), resource->resource) != objects.end()) {
			describe_resource(text, sizeof(text), resource);
			note("    among the allocations there: %p, %s\n", resource->resource, text);
			found++;
		}
		if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			continue;
		if (buffer_at(resource->resource, va)) {
			describe_resource(text, sizeof(text), resource);
			note("    at the address: %p, %s\n", resource->resource, text);
			found++;
		}
		for (const ShimResource::Spare &spare : resource->spares) {
			if (buffer_at(spare.resource, va)) {
				describe_resource(text, sizeof(text), resource);
				note("    at the address: %p, a resource kept for renaming %s\n", spare.resource, text);
				found++;
			}
		}
	}
	for (const std::vector<UploadPage> *list : pages) {
		for (const UploadPage &page : *list) {
			if (buffer_at(page.buffer, va)) {
				note("    at the address: %p, an upload buffer of the mods\n", page.buffer);
				found++;
			}
		}
	}
	if (!found)
		note("    nothing of the mods there\n");
	LeaveCriticalSection(&shim_lock);
}

// Nothing recorded or executed, or yet to be, uses it: none of our
// submissions since the GPU finished the last that did, nothing recorded on
// our list since (touched in this epoch is not enough: the fence also moves
// on for the game's lists while ours stays empty), and no list of the game,
// which keeps a reference until it has been executed (Dx12ShimPin), as does
// whatever else is yet to use it
static bool resource_idle(ShimResource *resource, ULONGLONG idle_since)
{
	if (resource->evicted || resource->foreign || !resource->resource || resource->allocated < EVICTED_BYTES_MIN
	    || resource->used_time > idle_since || !Dx12ShimFenceReached(resource->used_fence)
	    || (resource->touched_epoch == dx12_shim_epoch
		&& (list_used || !resource->subresource_states.empty() || resource->state != D3D12_RESOURCE_STATE_COMMON)))
		return false;
	resource->resource->AddRef();
	return resource->resource->Release() == 1;
}

// Under budget pressure prefer the source of a completed Vulkan texture
// copy. Sampling that image does not read the D3D12 resource. Still require
// the source's own fence, idle interval and reference checks.
static bool evict(UINT64 bytes, ULONGLONG idle_since, ULONGLONG copy_since = 0, bool emergency = false)
{
	std::vector<std::pair<ULONGLONG, ShimResource*>> idle;
	std::vector<ID3D12Pageable*> pageables;
	UINT64 freed = 0;

	for (ShimResource *resource : residents) {
		if (!emergency && resource->restored_time && present_time - resource->restored_time < 60000)
			continue;
		if (!resource_idle(resource, max(idle_since, copy_since)))
			continue;
		const bool copied = copy_since && resource->mirrored && resource->used_time <= copy_since
			&& resource->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && VkModsHasTextureCopy(resource);
		if (copied || resource->used_time <= idle_since)
			idle.push_back({ copied ? 0 : resource->used_time, resource });
	}
	std::sort(idle.begin(), idle.end());
	for (auto &entry : idle) {
		if (freed >= bytes)
			break;
		pageables.push_back(entry.second->resource);
		freed += entry.second->allocated;
	}
	if (pageables.empty() || FAILED(shim.device->Evict((UINT)pageables.size(), pageables.data())))
		return false;
	for (size_t i = 0; i < pageables.size(); ++i) {
		ShimResource *resource = idle[i].second;
		// Its transition to the common state at the next submission
		// has nothing to do, and would make it resident again
		if (resource->touched_epoch == dx12_shim_epoch) {
			Dx12ShimForgetResource(resource);
			resource->touched_epoch = 0;
		}
		resource->evicted = true;
	}
	dx12_memory.evicted += (LONG)pageables.size();
	dx12_memory.evicted_bytes += freed;
	dx12_memory.evictions += (LONG)pageables.size();
	dx12_memory.eviction_bytes += freed;
	return true;
}

static void evict_idle()
{
	DXGI_QUERY_VIDEO_MEMORY_INFO memory;
	ULONGLONG idle_ms = (ULONGLONG)G->dx12_evict_idle_seconds * 1000;
	UINT64 limit;

	if (present_time - evicted_time < EVICT_INTERVAL_MS)
		return;
	evicted_time = present_time;
	if (!G->dx12_evict_idle)
		return;
	if (!Dx12ShimProcessMemory(&memory) || !memory.Budget)
		return;
	limit = memory.Budget / 100 * G->dx12_evict_budget_percent;
	if (memory.CurrentUsage > limit && present_time >= idle_ms) {
		const ULONGLONG copy_since = vk_mods_active && !VkModsShareTextures()
			? present_time - min(idle_ms, EVICT_INTERVAL_MS) : 0;
		const UINT64 headroom = std::min<UINT64>(memory.Budget / 50, limit / 10);
		evict(std::min<UINT64>(memory.CurrentUsage - limit + headroom, 128ull << 20), present_time - idle_ms, copy_since);
	}
}

// Evicting only moves a resource out of the memory of the GPU: Windows keeps
// what it holds in the memory of the system, and a Vulkan game's device has
// its own copy of what a mod had it draw with, which stays where it is. So
// what came from a file and nothing else is let go of altogether once no
// command list has asked for it for dx12_unload_idle_seconds, or for
// dx12_unload_pressure_seconds while memory is short, and the next command
// list to ask loads the file again (ReleaseIdleFileResources), reading it on
// the thread that runs the command lists. Over all of the budget it is no
// less: most of what went after 5 s then was asked for again at once.
const ULONGLONG SHARED_FILE_GRACE_MS = 10000;
// Percent of the memory of the system in use
const DWORD SYSTEM_MEMORY_LOAD_HIGH = 85;
static LONG unloaded_resources;
// For vk_perf.txt: the times unload_idle looked, one a second, and those it
// found memory short
static LONG unload_looks, unload_looks_short;
// And how long the unused were kept for at the last look
static ULONGLONG unload_idle_ms;

static void unload_idle()
{
	static ULONGLONG unloaded_time;
	MEMORYSTATUSEX system = { sizeof(system) };
	DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
	ULONGLONG idle_ms;
	UINT64 shared, used;
	bool known;

	if (!G->dx12_unload_idle || present_time - unloaded_time < EVICT_INTERVAL_MS)
		return;
	unloaded_time = present_time;
	idle_ms = (ULONGLONG)G->dx12_unload_idle_seconds * 1000;
	// Short is over dx12_unload_budget_percent of the budget, more evicted
	// than dx12_unload_evicted_percent of it, or the memory of the system
	// nearly full. The use plus what was evicted against the share of the
	// budget evict_idle goes by, as it was at first, held nearly all the
	// time at 3840x2160: the game alone took 59 to 81% of a budget that
	// moves with the system, so some 2 GB of mods was enough, and a run with
	// 1.9 to 3.9 GB of them let go of 1187 resources in its first minutes
	// and read 249 back. With 90% of the budget or 2 GB evicted, a later run
	// with 2.0 to 5.3 GB evicted was short at nine looks of ten all the same
	// and let go of 3099, so what is evicted is taken by the budget too: a
	// quarter of the 15.2 GB of that run is 3.8 GB. Both numbers are from
	// those few runs on one card and no more than that.
	//
	// A texture the game's Vulkan device reads where this device has it
	// (make_shared_image) is in the use twice, once for each device, and in
	// the memory of the GPU once, as a probe of one texture after another
	// showed. So that much comes off the use here. evict_idle goes by the use
	// as it is: whether the system holds a process to its budget by the one
	// number or the other is not known.
	unload_looks++;
	known = Dx12ShimProcessMemory(&memory);
	shared = VkModsSharedTextureBytes();
	used = memory.CurrentUsage > shared ? memory.CurrentUsage - shared : 0;
	if ((known && used > memory.Budget / 100 * G->dx12_unload_budget_percent)
	    || (known && (UINT64)max(dx12_memory.evicted_bytes, 0ll) > memory.Budget / 100 * G->dx12_unload_evicted_percent)
	    || (GlobalMemoryStatusEx(&system) && system.dwMemoryLoad >= SYSTEM_MEMORY_LOAD_HIGH)) {
		unload_looks_short++;
		idle_ms = min(idle_ms, (ULONGLONG)G->dx12_unload_pressure_seconds * 1000);
	}
	unload_idle_ms = idle_ms;
	// A view the context remembers keeps its resource
	if (dx12_shim && dx12_shim->hacker_context)
		dx12_shim->hacker_context->ExpireUnusedShaderResourceViews();
	unloaded_resources += ReleaseIdleFileResources(present_time, idle_ms);
	// What several sections loaded from identical files goes with the last
	// of them
	ReleaseUnusedSharedFileResources(present_time, SHARED_FILE_GRACE_MS);
}

// CreateCommittedResource waits on the CPU until what it made is resident,
// a millisecond or two for a texture of a few tens of MB, and so does
// MakeResident for an evicted one. Instead a resource of a mod is made
// resident on the GPU's time, and a queue about to execute what uses resources
// of the mods waits there for the last that was asked for. NULL where that
// cannot be done:
static ID3D12Device3 *residency_device;
static ID3D12Fence *residency_fence;
static std::mutex residency_lock;
static std::atomic<UINT64> residency_asked;
// The value of residency_fence a resource is in the memory of the GPU at, kept
// with the D3D12 resource itself as private data: a ShimResource has another
// when it is renamed, and those it had as spares. None for one that was made
// there, or brought back with MakeResident.
static const GUID residency_value_guid = {0x6f1aad70, 0xbc44, 0x4245, {0xbf, 0x00, 0xb9, 0xa6, 0x31, 0x3f, 0xc2, 0xed}};
// For vk_perf.txt: the submissions that had nothing of the mods to execute
// while a resource was still on its way into the memory of the GPU, and that
// another device was to wait for before reading there (Dx12ShimSubmit with
// read_elsewhere), which had the queue wait for the resource and signal the
// fence for that alone. And for how long the fence was held up by it: from
// the submission to the first call that found the fence there, so no less
// than it took, and up to a frame more.
static LONG residency_waits;
static LONG64 residency_wait_ticks;
// The value of the fence the last of them had signalled, 0 once it is reached
static UINT64 residency_wait_fence;
static LARGE_INTEGER residency_wait_start;

static void residency_wait_over()
{
	LARGE_INTEGER now;

	if (!residency_wait_fence || fence->GetCompletedValue() < residency_wait_fence)
		return;
	QueryPerformanceCounter(&now);
	residency_wait_ticks += now.QuadPart - residency_wait_start.QuadPart;
	residency_wait_fence = 0;
}

static HRESULT enqueue_make_resident(ID3D12Pageable *pageable, Dx12ResourceCreationTiming *timing = nullptr,
		D3D12_RESIDENCY_FLAGS flags = D3D12_RESIDENCY_FLAG_NONE)
{
	LARGE_INTEGER start, acquired, end;

	if (timing)
		QueryPerformanceCounter(&start);
	// The fence is signalled in the order of the values
	std::lock_guard<std::mutex> lock(residency_lock);
	if (timing)
		QueryPerformanceCounter(&acquired);
	UINT64 value = residency_asked + 1;
	HRESULT hr = residency_device->EnqueueMakeResident(flags, 1, &pageable, residency_fence, value);
	if (timing) {
		QueryPerformanceCounter(&end);
		timing->residency_lock_ticks += acquired.QuadPart - start.QuadPart;
		timing->residency_request_ticks += end.QuadPart - acquired.QuadPart;
		timing->residency_requested = true;
	}

	if (SUCCEEDED(hr)) {
		residency_asked = value;
		pageable->SetPrivateData(residency_value_guid, sizeof(value), &value);
	}
	return hr;
}

static void residency_init()
{
	if (FAILED(shim.device->QueryInterface(IID_PPV_ARGS(&residency_device))))
		return;
	if (FAILED(shim.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&residency_fence)))) {
		residency_device->Release();
		residency_device = NULL;
	}
}

static HRESULT create_committed_default_resource(const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags,
		const D3D12_RESOURCE_DESC *desc, ID3D12Resource **resource, Dx12ResourceCreationTiming *timing)
{
	LARGE_INTEGER start, end;

	if (timing)
		QueryPerformanceCounter(&start);
	HRESULT hr = shim.device->CreateCommittedResource(&heap, flags, desc,
			D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(resource));
	if (timing) {
		QueryPerformanceCounter(&end);
		timing->create_ticks += end.QuadPart - start.QuadPart;
		timing->create_calls++;
	}
	return hr;
}

HRESULT Dx12ShimCreateResource(const D3D12_RESOURCE_DESC *desc, ID3D12Resource **resource,
		Dx12ResourceCreationTiming *timing)
{
	D3D12_HEAP_PROPERTIES heap = {};
	HRESULT hr;
	Dx12ShimDoing doing("making a resource for a mod");

	// A texture the game's Vulkan device may be to draw with is made so that
	// that device can have an image in the same memory (make_shared_image of
	// vk/VkDrawPath.cpp) rather than a copy of it in memory of its own
	const D3D12_HEAP_FLAGS shared = vk_mods_active && VkModsShareTextures()
		&& desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc->DepthOrArraySize == 1
		&& desc->SampleDesc.Count == 1 && !(desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
		? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE;

	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	hr = E_FAIL;
	for (D3D12_HEAP_FLAGS flags : { shared, D3D12_HEAP_FLAG_NONE }) {
		if (residency_device && SUCCEEDED(create_committed_default_resource(heap, flags | D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT,
				desc, resource, timing))) {
			hr = enqueue_make_resident(*resource, timing);
			if (SUCCEEDED(hr))
				return hr;
			(*resource)->Release();
			*resource = NULL;
		}

		hr = create_committed_default_resource(heap, flags, desc, resource, timing);
		if (SUCCEEDED(hr) || !flags)
			return hr;
	}
	return hr;
}

// Every use of an evicted resource is recorded after this and executed by a
// queue that calls Dx12ShimResidencyWait first, so it need not be resident
// before then. MakeResident would hold the draw up until it is, which with a
// party of a few characters' mods switched in is many of them in a row.
static HRESULT make_resident_again(ID3D12Pageable *pageable)
{
	if (residency_device)
		return enqueue_make_resident(pageable);
	return shim.device->MakeResident(1, &pageable);
}

bool Dx12ShimReadGameResource(ID3D12Resource *resource)
{
	if (ShimNative())
		return false;
	static unsigned noted;
	Dx12GameReadResult result = Dx12GameRead(resource, GetTickCount64(), Dx12ShimPendingFence(), make_resident_again);
	D3D12_RESOURCE_DESC desc;

	// The fence of the read is signalled with the next submission even if
	// the caller records nothing after all, which would otherwise hold its
	// Evict calls back for good
	if (result != DX12_GAME_READ_FAILED)
		Dx12ShimList();
	if (result == DX12_GAME_READ_RESIDENT)
		return true;
	if (result == DX12_GAME_READ_RESTORED)
		dx12_memory.game_restores++;
	else
		dx12_memory.game_restore_failures++;
	if (noted < 20) {
		noted++;
		desc = resource->GetDesc();
		Dx12LogInfo("A resource of the game that it had evicted was to be read by a list of ours (%s, %llu x %u, format %u): %s\n",
			desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? "buffer" : "texture", desc.Width, desc.Height, desc.Format,
			result == DX12_GAME_READ_RESTORED ? "made resident again" : "making it resident failed, the read is left out");
	}
	return result == DX12_GAME_READ_RESTORED;
}

static void trim_spares()
{
	static ULONGLONG trimmed_time;

	if (present_time - trimmed_time < EVICT_INTERVAL_MS)
		return;
	trimmed_time = present_time;
	ShimTrimSpares();
}

// Passes on the Evict calls of the game held back for reads of lists of ours
// that are over, see Dx12GameEvict
static void release_held_evictions()
{
	static ULONGLONG released_time;
	std::vector<Dx12HeldEviction> expired;
	ID3D12Pageable *pageable;

	if (present_time - released_time < EVICT_INTERVAL_MS)
		return;
	released_time = present_time;
	Dx12TakeExpiredEvictions(present_time - DX12_GAME_READ_HOLD_MS, Dx12ShimFenceReached, &expired);
	for (Dx12HeldEviction &held : expired) {
		pageable = held.resource;
		InterlockedAdd(&dx12_memory.game_evictions_passed, held.count);
		for (; held.count; held.count--)
			shim.device->Evict(1, &pageable);
		held.resource->Release();
	}
}

void Dx12ShimResidencyWait(ID3D12CommandQueue *queue)
{
	UINT64 value = residency_asked;

	if (value && residency_fence->GetCompletedValue() < value) {
		Dx12ShimDoing doing("having a queue wait for resources to be in the memory of the GPU");

		if (SUCCEEDED(queue->Wait(residency_fence, value)))
			Dx12GpuTimingWaited(queue, residency_fence, value, true);
	}
}

bool Dx12ShimAwaitResident(ShimResource *resource, DWORD wait_ms, bool *resident, LONGLONG *wait_ticks)
{
	static HANDLE reached = CreateEvent(NULL, FALSE, FALSE, NULL);
	UINT size = sizeof(UINT64);
	LARGE_INTEGER start, end;
	UINT64 value = 0;

	*resident = false;
	// Asked back first if it is evicted, which is another value to wait for
	if (!Dx12ShimUseResource(resource))
		return false;
	if (!residency_fence || FAILED(resource->resource->GetPrivateData(residency_value_guid, &size, &value))
	    || residency_fence->GetCompletedValue() >= value) {
		*resident = true;
		return true;
	}
	if (!wait_ms || !reached)
		return false;

	Dx12ShimDoing doing("waiting for a texture of a mod to be in the memory of the GPU before the game's device is given that memory");

	QueryPerformanceCounter(&start);
	if (SUCCEEDED(residency_fence->SetEventOnCompletion(value, reached))) {
		const ULONGLONG deadline = GetTickCount64() + wait_ms;
		ULONGLONG now;

		// An earlier wait that gave up can still signal the event
		while (WaitForSingleObject(reached, wait_ms) == WAIT_OBJECT_0 && residency_fence->GetCompletedValue() < value
		    && (now = GetTickCount64()) < deadline)
			wait_ms = (DWORD)(deadline - now);
	}
	QueryPerformanceCounter(&end);
	*wait_ticks += end.QuadPart - start.QuadPart;
	return residency_fence->GetCompletedValue() >= value;
}

static void restored(ShimResource *resource)
{
	resource->evicted = false;
	resource->restored_time = present_time;
	dx12_memory.evicted--;
	dx12_memory.evicted_bytes -= resource->allocated;
	dx12_memory.restores++;
	dx12_memory.restore_bytes += resource->allocated;
}

static void prefetch_companion(ULONGLONG last, ULONGLONG previous)
{
	static UINT checked;
	if (!previous || !last || !residency_device || !G->dx12_evict_idle || checked == presents)
		return;
	checked = presents;
	DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
	if (!Dx12ShimProcessMemory(&memory) || !memory.Budget)
		return;
	const UINT64 limit = memory.Budget / 100 * std::min<UINT>(75, G->dx12_evict_budget_percent);
	if (memory.CurrentUsage >= limit)
		return;
	// One small allocation used in both of the same preceding frames.
	// Speculation must never trigger the synchronous fallback or evict others.
	for (auto *other : residents) {
		if (!other->evicted || other->used_time != last || other->previous_use != previous
				|| other->allocated > std::min<UINT64>(32ull << 20, limit - memory.CurrentUsage))
			continue;
		if (SUCCEEDED(enqueue_make_resident(other->resource, nullptr, D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET))) {
			restored(other);
			Dx12DumpNote("Prefetched %llu bytes used with a restored resource in both previous uses\n", other->allocated);
		}
		break;
	}
}

bool Dx12ShimUseResource(ShimResource *resource)
{
	if (ShimNative())
		return resource && resource->vk;
	static bool failed;
	LARGE_INTEGER start, end;
	ID3D12Pageable *pageable = resource->resource;
	HRESULT hr;

	const auto last = resource->used_time, previous = resource->previous_use;
	if (last != present_time) {
		resource->previous_use = last;
		resource->used_time = present_time;
	}
	resource->used_fence = Dx12ShimPendingFence();
	if (!resource->evicted)
		return true;
	// Each try takes long, and a frame has many uses: once one failed,
	// the rest wait for the next present
	if (failed_present == presents) {
		dx12_memory.restore_failures++;
		return false;
	}

	QueryPerformanceCounter(&start);
	{
		Dx12ShimDoing doing("bringing an evicted resource of a mod back into the memory of the GPU");

		hr = make_resident_again(pageable);
		// With room made by evicting whatever else is not in use, short
		// of what was used since the last present
		if (FAILED(hr) && evict(resource->allocated, present_time - 1, 0, true))
			hr = make_resident_again(pageable);
	}
	QueryPerformanceCounter(&end);
	dx12_memory.restore_ticks += end.QuadPart - start.QuadPart;
	if (FAILED(hr)) {
		static unsigned noted;
		if (!failed)
			Dx12LogInfo("*** Failed to make a resource of a mod resident again, what uses it is left out until it can be: 0x%x\n", hr);
		if (noted < 5) {
			DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};

			noted++;
			Dx12ShimProcessMemory(&memory);
			Dx12EventNote("*** A resource of a mod (%llu MB) could not be brought back into the memory of the GPU (0x%x) with %llu of %llu MB "
				"in use: what uses it is left out for this frame", resource->allocated >> 20, hr,
				memory.CurrentUsage >> 20, memory.Budget >> 20);
		}
		failed = true;
		failed_present = presents;
		dx12_memory.restore_failures++;
		return false;
	}
	restored(resource);
	prefetch_companion(last, previous);
	return true;
}

// -----------------------------------------------------------------------------
// Game lists

const UINT64 GAME_UPLOAD_BLOCK_SIZE = 1 << 20;

// For how long the lists of a queue go without the mods the first time it
// could not be made to wait for them. Each time again it is twice as long,
// unless the queue could wait for this many times as long as the last time.
const UINT UNORDERED_FRAMES = 30;
const UINT UNORDERED_FORGET_TIMES = 4;
const ULONGLONG FOREIGN_SIGNAL_RETRY_MS = 100;

const size_t GAME_UPLOAD_BLOCKS_KEPT = 8;

// The upload buffer being handed out for game lists. Those that are full are
// kept alive by the lists and buffers using them, and a few of them by a
// reference of ours as well: once that is the only one left, the lists have
// been executed and the buffers have their contents elsewhere, and the block
// is handed out again.
static UploadPage game_upload;
static std::vector<UploadPage> game_upload_full;

static bool next_game_upload(UploadPage *page)
{
	size_t i;

	for (i = 0; i < game_upload_full.size(); i++) {
		game_upload_full[i].buffer->AddRef();
		if (game_upload_full[i].buffer->Release() != 1)
			continue;
		*page = game_upload_full[i];
		page->used = 0;
		game_upload_full.erase(game_upload_full.begin() + i);
		return true;
	}
	return create_upload_buffer(GAME_UPLOAD_BLOCK_SIZE, page);
}

bool Dx12ShimPin(Dx12GraphicsCommandList *list, IUnknown *object)
{
	if (ShimNative())
		return false;
	IUnknown **pinned = &list->mPinned[((UINT64)(uintptr_t)object * 0x9e3779b97f4a7c15ull) >> 59];

	// What was done to the object for the list is in the submission being
	// recorded, if not in one before it
	list->mShimFence = Dx12ShimPendingFence();
	if (*pinned == object)
		return false;
	*pinned = object;
	object->AddRef();
	list->mPins.push_back(object);
	return true;
}

static HRESULT signal_shim_queue(UINT64 value)
{
	Dx12QueueLock(shim.queue);
	HRESULT hr = shim.queue->Signal(fence, value);
	if (SUCCEEDED(hr)) {
		last_shim_signal = value;
		Dx12QueueSignalled(shim.queue, fence, value);
	}
	Dx12QueueUnlock(shim.queue);
	if (FAILED(hr))
		Dx12LogInfo("*** Shim queue could not signal fence %llu (0x%x)\n", value, hr);
	return hr;
}

static void set_queue_unordered(ForeignQueue *foreign, bool unordered, const char *why = "");

static bool submit_foreign_signal(ForeignQueue *foreign)
{
	if (!foreign->fence) {
		ID3D12Device *device;
		if (FAILED(foreign->queue->GetDevice(IID_PPV_ARGS(&device))))
			return false;
		HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&foreign->fence));
		device->Release();
		if (FAILED(hr))
			return false;
	}
	UINT64 next = foreign->signalled + 1;
	if (FAILED(foreign->queue->Signal(foreign->fence, next)))
		return false;
	foreign->signalled = next;
	return true;
}

static bool signal_foreign_queue(ForeignQueue *foreign)
{
	if (foreign->unsignalled.empty())
		return true;
	if (!submit_foreign_signal(foreign)) {
		// Only the original queue can signal completion of those executions.
		foreign->retry_queue = foreign->queue;
		foreign->retry_signal_after = GetTickCount64() + FOREIGN_SIGNAL_RETRY_MS;
		return false;
	}
	for (IUnknown *object : foreign->unsignalled) {
		foreign->uses.push_back({object, foreign->signalled});
		foreign->retired.push_back({object, foreign->signalled});
	}
	foreign->unsignalled.clear();
	return true;
}

void Dx12ShimPinsExecuted(ID3D12CommandQueue *queue, std::vector<IUnknown*> *pins, std::vector<IUnknown*> *first)
{
	if (ShimNative())
		return;
	Dx12ShimLock();
	if (dx12_shim && queue == shim.queue) {
		end_game_uses(first, &GameUses::pending);
		// What another thread recorded since the queue proxy had our
		// list executed was promised the value signalled next
		Dx12ShimSubmit();
		signal_shim_queue(++fence_signalled);
		InterlockedIncrement64(&dx12_stats.pin_signals);
		for (IUnknown *object : *pins)
			retired.push_back({ object, fence_signalled });
	} else {
		ForeignQueue *foreign = foreign_queue(queue);

		InterlockedIncrement64(&dx12_stats.pin_lates);
		for (IUnknown *object : *pins) {
			game_uses[object].foreign++;
			foreign->unsignalled.push_back(object);
		}
		end_game_uses(first, &GameUses::pending);
		if (!signal_foreign_queue(foreign)) {
			if (!foreign->unordered) {
				foreign->unordered_frames = UNORDERED_FRAMES;
				set_queue_unordered(foreign, true, "the queue could not signal a fence for its pins");
			}
			foreign->unordered_until = dx12_frame + foreign->unordered_frames;
		}
	}
	pins->clear();
	Dx12ShimUnlock();
}

bool Dx12ShimQueueUnordered(ID3D12CommandQueue *queue)
{
	if (ShimNative())
		return true;
	if (!queue || !have_unordered_queues.load())
		return false;
	AcquireSRWLockShared(&unordered_queues_lock);
	auto found = unordered_queues.find(queue);
	bool unordered = found != unordered_queues.end() && !found->second->gone.load();
	ReleaseSRWLockShared(&unordered_queues_lock);
	return unordered;
}

static void set_queue_unordered(ForeignQueue *foreign, bool unordered, const char *why)
{
	if (foreign->unordered == unordered)
		return;
	AcquireSRWLockExclusive(&unordered_queues_lock);
	if (unordered) {
		unordered_queues[foreign->queue] = foreign;
	} else {
		auto found = unordered_queues.find(foreign->queue);
		if (found != unordered_queues.end() && found->second == foreign)
			unordered_queues.erase(found);
	}
	have_unordered_queues = !unordered_queues.empty();
	ReleaseSRWLockExclusive(&unordered_queues_lock);
	foreign->unordered = unordered;
	dx12_draw_generation++;
	if (foreign->gone.load())
		return;
	if (unordered) {
		Dx12LogInfo("*** ID3D12CommandQueue %p cannot safely use mod resources for at least %u frames: %s\n",
			foreign->queue, foreign->unordered_frames, why);
		Dx12DumpNote("*** Frame %u: ID3D12CommandQueue %p cannot safely use mod resources for at least %u frames: %s\n",
			dx12_frame, foreign->queue, foreign->unordered_frames, why);
	} else {
		Dx12LogInfo("ID3D12CommandQueue %p can be made to wait for the mods again\n", foreign->queue);
	}
}

void Dx12ShimQueueWaits(ID3D12CommandQueue *queue, UINT64 needed, bool uses_mods)
{
	if (ShimNative())
		return;
	ForeignQueue *foreign;
	bool ordered = true;
	char why[512] = "";

	Dx12ShimLock();
	if (dx12_shim && queue != shim.queue) {
		foreign = foreign_queue(queue);
		if (!signal_foreign_queue(foreign)) {
			ordered = false;
			strcpy_s(why, "the queue could not signal a fence for its pins");
		}
		// Nothing was recorded since for a value not signalled yet
		needed = needed ? min(needed, fence_signalled) : fence_signalled;
		if (ordered && foreign->waited < needed && fence->GetCompletedValue() < needed) {
			// Our queue may be behind a wait for what this one is
			// yet to be handed, and would then never get to it
			if (last_shim_signal < needed)
				signal_shim_queue(fence_signalled);
			if (!Dx12QueueCanWait(queue, fence, needed, foreign->unordered ? NULL : why, sizeof(why))) {
				ordered = false;
			} else if (uses_mods) {
				HRESULT hr = Dx12QueueWait(queue, fence, needed);
				if (SUCCEEDED(hr)) {
					Dx12GpuTimingWaited(queue, fence, needed, true);
					foreign->waited = needed;
					InterlockedIncrement64(&dx12_stats.queue_waits);
				} else {
					ordered = false;
					_snprintf_s(why, sizeof(why), _TRUNCATE, "ID3D12CommandQueue::Wait failed with 0x%x", hr);
				}
			}
		}

		if (!ordered) {
			if (uses_mods)
				InterlockedIncrement64(&dx12_stats.queue_waits_skipped);
			if (!foreign->unordered) {
				if (!foreign->unordered_frames
				    || dx12_frame - foreign->ordered_since >= foreign->unordered_frames * UNORDERED_FORGET_TIMES)
					foreign->unordered_frames = UNORDERED_FRAMES;
				else
					foreign->unordered_frames = min(foreign->unordered_frames * 2, 1u << 20);
				set_queue_unordered(foreign, true, why);
			}
			foreign->unordered_until = dx12_frame + foreign->unordered_frames;
		} else if (foreign->unordered && (int)(dx12_frame - foreign->unordered_until) >= 0) {
			set_queue_unordered(foreign, false);
			foreign->ordered_since = dx12_frame;
		}
	}
	Dx12ShimUnlock();
}

void Dx12ShimPinsInherited(Dx12GraphicsCommandList *list, Dx12GraphicsCommandList *bundle)
{
	if (ShimNative())
		return;
	Dx12ShimLock();
	for (IUnknown *object : bundle->mPins) {
		ID3D12Resource *resource;

		if (!Dx12ShimPin(list, object))
			continue;
		// A resource is in use by the list now, see game_uses. The
		// bundle's own uses stay until it is reset: it may be
		// executed again by another list, with what it was recorded
		// with.
		if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource)))) {
			game_uses[object].pending++;
			if (bundle->mShimReads.contains(resource))
				list->mShimReads.insert(resource);
			resource->Release();
		}
	}
	Dx12ShimUnlock();
}

void Dx12ShimPinsAbandoned(std::vector<IUnknown*> *pins, bool executed)
{
	if (ShimNative())
		return;
	if (!executed) {
		Dx12ShimLock();
		end_game_uses(pins, &GameUses::pending);
		Dx12ShimUnlock();
	}
	for (IUnknown *object : *pins)
		object->Release();
	pins->clear();
}

// What the memory of the mods is made up of: the resources there are by what
// they are, those of the same kind as one, the kinds that take the most first.
// A buffer by its size, a texture by its size, levels and format; "written"
// for what a shader or a draw can write.
static std::string resource_kinds()
{
	struct Kind {
		UINT count, evicted;
		UINT64 bytes;
	};
	const size_t KINDS_SHOWN = 14;
	std::map<std::tuple<int, UINT64, UINT, UINT, int, int>, Kind> kinds;
	std::vector<std::pair<UINT64, const std::pair<const std::tuple<int, UINT64, UINT, UINT, int, int>, Kind>*>> order;
	std::string text;
	char part[160];

	for (const ShimResource *resource : residents) {
		const D3D12_RESOURCE_DESC &desc = resource->desc;
		Kind &kind = kinds[std::make_tuple((int)desc.Dimension, desc.Width, desc.Height, (UINT)desc.MipLevels,
			(int)desc.Format, (int)desc.Flags)];

		kind.count++;
		kind.evicted += resource->evicted;
		kind.bytes += resource->allocated;
	}
	for (const auto &kind : kinds)
		order.push_back({ kind.second.bytes, &kind });
	std::sort(order.begin(), order.end(), [](const auto &a, const auto &b) { return a.first > b.first; });

	for (size_t i = 0; i < order.size() && i < KINDS_SHOWN; i++) {
		const auto &key = order[i].second->first;
		const Kind &kind = order[i].second->second;
		const bool written = !!(std::get<5>(key) & (D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
			| D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));

		if (std::get<0>(key) == D3D12_RESOURCE_DIMENSION_BUFFER) {
			sprintf_s(part, "%s%u buffers of %llu KB%s, %llu MB (%u evicted)", i ? "; " : "", kind.count,
				std::get<1>(key) >> 10, written ? " written" : "", kind.bytes >> 20, kind.evicted);
		} else {
			sprintf_s(part, "%s%u textures %llux%u with %u levels of format %d%s, %llu MB (%u evicted)", i ? "; " : "",
				kind.count, std::get<1>(key), std::get<2>(key), std::get<3>(key), std::get<4>(key),
				written ? " written" : "", kind.bytes >> 20, kind.evicted);
		}
		text += part;
	}
	sprintf_s(part, "; %zu kinds in all", kinds.size());
	text += part;
	return text;
}

// What dx12_perf has summed since the last line, for a frame of the game: one
// its Vulkan device presented, or one of the D3D12 swap chain where the game
// draws with D3D12.
static void perf_line()
{
	const ULONGLONG INTERVAL_MS = 10000;
	static Dx12Perf last;
	static ULONGLONG last_time;
	static UINT64 last_tsc;
	static LARGE_INTEGER last_counter;
	static UINT last_presents, last_vk_frame, last_frame_no;
	static LONG last_evictions, last_restores;
	static LONG64 last_eviction_bytes, last_restore_ticks;
	static LONG last_made, last_gone;
	static LONG64 last_made_bytes, last_gone_bytes;
	static CopyPoolStats last_pools;
	static LONG last_looks, last_looks_short;
	MEMORYSTATUSEX system = { sizeof(system) };
	DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
	LARGE_INTEGER counter, frequency;
	double seconds, tick_ms, ms, each, frames;
	Dx12Perf now, d;
	UINT64 tsc;
	int part;

	if (last_time && present_time - last_time < INTERVAL_MS)
		return;
	now = dx12_perf;
	tsc = __rdtsc();
	QueryPerformanceCounter(&counter);
	QueryPerformanceFrequency(&frequency);
	if (last_time && tsc > last_tsc && counter.QuadPart > last_counter.QuadPart) {
		const UINT game_frames = vk_frame - last_vk_frame, shown = presents - last_presents;
		const UINT numbered = G->frame_no - last_frame_no;
		// The counts of evictions are set to nothing by a report of the
		// diagnosis that has one
		const LONG evictions = dx12_memory.evictions - (dx12_memory.evictions >= last_evictions ? last_evictions : 0);
		const LONG restores = dx12_memory.restores - (dx12_memory.restores >= last_restores ? last_restores : 0);
		const LONG64 eviction_bytes = dx12_memory.eviction_bytes
			- (dx12_memory.eviction_bytes >= last_eviction_bytes ? last_eviction_bytes : 0);
		const LONG64 restore_ticks = dx12_memory.restore_ticks
			- (dx12_memory.restore_ticks >= last_restore_ticks ? last_restore_ticks : 0);

		for (part = 0; part < DX12_PERF_PARTS; part++) {
			d.ticks[part] = now.ticks[part] - last.ticks[part];
			d.count[part] = now.count[part] - last.count[part];
		}
		seconds = (double)(counter.QuadPart - last_counter.QuadPart) / frequency.QuadPart;
		// A frame of the game is one FRAME_NUMBER counts: its Vulkan
		// device presents the pictures frame generation makes as well
		frames = numbered ? numbered : game_frames ? game_frames : shown ? shown : 1;
		// Of a tick
		tick_ms = seconds * 1000 / (tsc - last_tsc);
		// and for a frame
		ms = tick_ms / frames;
		each = 1 / frames;
		Dx12ShimProcessMemory(&memory);
		GlobalMemoryStatusEx(&system);
		UINT64 vk_textures, vk_buffers, vk_shared_bytes;
		UINT vk_shared;
		VkModsMemory(&vk_textures, &vk_buffers, &vk_shared, &vk_shared_bytes);

		Dx12PerfNote("%.1f frames a second of the game, %.1f presented by its Vulkan device and %.1f by the D3D12 swap chain. "
			"For a frame: lock held %.2f ms in %.0f turns, waited for %.2f ms %.0f times; [Present] at the frame boundary "
			"%.2f ms in %.2f passes (input %.2f, noting the variables %.2f, the commands %.2f, activity %.2f, the post "
			"commands %.2f, the rest %.2f), all of a present %.2f ms; %.0f commands of command lists run; draws: %.0f seen, "
			"%.0f with a pipeline no mod is for, the engine run for %.0f in %.2f ms (lists before %.2f, after %.2f) of "
			"which %.0f had nothing skipped or drawn; stopped for settings %.0f, lists %.0f, an index count %.0f, a "
			"constant buffer %.0f; before submissions %.2f ms, %.1f waiting on the CPU and %.1f on the GPU; waiting for "
			"the D3D12 device %.2f ms, %.2f times; list of mods executed %.1f times, %.2f ms; constants read %.2f ms, "
			"%.0f KB; storage buffers %.2f ms, %.0f KB read, %.0f KB uploaded; the game's present calls %.2f ms. "
			"GPU memory %llu of %llu MB (%llu MB of that is the textures the game's device reads where the D3D12 device has "
			"them, which the system counts for each device: the memory they take is that much less), of mods %lld MB; "
			"mods evicted %ld (%lld MB), brought back %ld in %.1f ms; "
			"%ld MB of that evicted now; on the game's device %llu MB for textures of mods and %llu MB for their meshes; "
			"%ld unused resources of files let go of, %u loaded again, %u copies kept by commands let go of "
			"(%u resources, %llu MB); "
			"%u textures (%llu MB) read by the game's device where the D3D12 device has them; "
			"%llu MB of private memory in the process, %llu MB of commit left in the system; "
			"memory was short for the unused resources of files at %ld of the %ld looks since the last line, one a second",
			numbered / seconds, game_frames / seconds, shown / seconds,
			d.ticks[DX12_PERF_LOCK_HELD] * ms, d.count[DX12_PERF_LOCK_HELD] * each,
			d.ticks[DX12_PERF_LOCK_WAIT] * ms, d.count[DX12_PERF_LOCK_WAIT] * each,
			d.ticks[DX12_PERF_BOUNDARY] * ms, d.count[DX12_PERF_BOUNDARY] * each,
			(now.boundary[DX12_PERF_BOUNDARY_INPUT] - last.boundary[DX12_PERF_BOUNDARY_INPUT]) * ms,
			(now.boundary[DX12_PERF_BOUNDARY_SNAPSHOT] - last.boundary[DX12_PERF_BOUNDARY_SNAPSHOT]) * ms,
			(now.boundary[DX12_PERF_BOUNDARY_PRESENT] - last.boundary[DX12_PERF_BOUNDARY_PRESENT]) * ms,
			(now.boundary[DX12_PERF_BOUNDARY_ACTIVITY] - last.boundary[DX12_PERF_BOUNDARY_ACTIVITY]) * ms,
			(now.boundary[DX12_PERF_BOUNDARY_POST] - last.boundary[DX12_PERF_BOUNDARY_POST]) * ms,
			(now.boundary[DX12_PERF_BOUNDARY_REST] - last.boundary[DX12_PERF_BOUNDARY_REST]) * ms,
			d.ticks[DX12_PERF_PRESENT] * ms, (now.commands - last.commands) * each,
			(now.game_draws - last.game_draws) * each, (now.unwanted_draws - last.unwanted_draws) * each,
			d.count[DX12_PERF_DRAWS] * each, d.ticks[DX12_PERF_DRAWS] * ms,
			(now.before_draw_ticks - last.before_draw_ticks) * ms, (now.after_draw_ticks - last.after_draw_ticks) * ms,
			(now.idle_draws - last.idle_draws) * each,
			(now.slow[0] - last.slow[0]) * each, (now.slow[1] - last.slow[1]) * each,
			(now.slow[2] - last.slow[2]) * each, (now.slow[3] - last.slow[3]) * each,
			d.ticks[DX12_PERF_TRANSFERS] * ms, (now.transfers_waited - last.transfers_waited) * each,
			(now.transfers_chained - last.transfers_chained) * each,
			d.ticks[DX12_PERF_GPU_WAIT] * ms, d.count[DX12_PERF_GPU_WAIT] * each,
			d.count[DX12_PERF_SUBMIT] * each, d.ticks[DX12_PERF_SUBMIT] * ms,
			d.ticks[DX12_PERF_CONSTANTS] * ms, (now.constants_bytes - last.constants_bytes) * each / 1024,
			d.ticks[DX12_PERF_STORAGE] * ms, (now.storage_bytes - last.storage_bytes) * each / 1024,
			(now.uploaded_bytes - last.uploaded_bytes) * each / 1024,
			(now.game_present_ticks - last.game_present_ticks) * ms,
			memory.CurrentUsage >> 20, memory.Budget >> 20, vk_shared_bytes >> 20,
			(dx12_memory.texture_bytes + dx12_memory.buffer_bytes) >> 20,
			evictions, eviction_bytes >> 20, restores, restore_ticks * 1000.0 / frequency.QuadPart,
			(LONG)(dx12_memory.evicted_bytes >> 20), vk_textures >> 20, vk_buffers >> 20,
			unloaded_resources, file_resources_loaded_again, idle_copies_released,
			idle_copy_resources, idle_copy_bytes >> 20,
			vk_shared, vk_shared_bytes >> 20,
			process_private_bytes() >> 20, system.ullAvailPageFile >> 20,
			unload_looks_short - last_looks_short, unload_looks - last_looks);

		Dx12PerfNote("  The resources of mods on the D3D12 device: %ld textures (%lld MB) and %ld buffers (%lld MB); since the last "
			"line %ld were made (%lld MB) and %ld let go of (%lld MB); the most by kind: %s",
			dx12_memory.textures, dx12_memory.texture_bytes >> 20, dx12_memory.buffers, dx12_memory.buffer_bytes >> 20,
			resources_made - last_made, (resources_made_bytes - last_made_bytes) >> 20,
			resources_gone - last_gone, (resources_gone_bytes - last_gone_bytes) >> 20, resource_kinds().c_str());

		Dx12PerfNote("  Destroyed once the lock was let go of, since the last line: %lld objects of the game's device, with %lld MB "
			"of its memory (%lld MB of that the memory of textures the D3D12 device has), and %lld references to objects of "
			"the D3D12 device, by a thread %lld times, in %.1f ms in all and %.1f ms at the longest",
			now.doomed_objects - last.doomed_objects, (now.doomed_bytes - last.doomed_bytes) >> 20,
			(now.doomed_shared_bytes - last.doomed_shared_bytes) >> 20, now.doomed_references - last.doomed_references,
			now.doomed_turns - last.doomed_turns, (now.doomed_ticks - last.doomed_ticks) * tick_ms,
			InterlockedExchange64(&dx12_perf.doomed_longest, 0) * tick_ms);

		Dx12PerfNote("  Buffers that copies keep for the sizes they were asked for: %ld (%lld MB) by commands that copy to a slot "
			"and %ld (%lld MB) by custom resources; since the last line %ld were made for a size none was kept for, "
			"%ld (%lld MB) let go of when another size was asked for, unused for %llu s or more than %zu to a command or "
			"resource, and %ld (%lld MB) let go of by the look once a second, which no copy had asked for in the time the "
			"unused resources of files are kept (%llu s at the last look)",
			copy_pool_stats.buffers[0], copy_pool_stats.buffer_bytes[0] >> 20,
			copy_pool_stats.buffers[1], copy_pool_stats.buffer_bytes[1] >> 20,
			copy_pool_stats.made - last_pools.made, copy_pool_stats.trimmed - last_pools.trimmed,
			(copy_pool_stats.trimmed_bytes - last_pools.trimmed_bytes) >> 20,
			COPY_POOL_IDLE_MS / 1000, COPY_POOL_BUFFERS_MAX,
			copy_pool_stats.swept - last_pools.swept, (copy_pool_stats.swept_bytes - last_pools.swept_bytes) >> 20,
			unload_idle_ms / 1000);

		static UINT last_missed[5], last_of_game, last_unshared, last_shown_evicted, last_shown_stale;
		static LONG last_waits;
		static LONG64 last_wait_ticks;
		static UINT last_shared[4];
		static LONGLONG last_shared_wait_ticks;
		UINT missed[5], of_game, unshared, shown_evicted, shown_stale, without_image, shared[4];
		LONGLONG shared_wait_ticks;
		VkModsTexturesMissed(missed, &of_game, &unshared, &shown_evicted, &shown_stale, &without_image);
		VkModsTexturesShared(shared, &shared_wait_ticks);
		residency_wait_over();
		Dx12PerfNote("  Draws left with the game's own texture where a mod had set one, since the last line: %u for what has no "
			"resource of the D3D12 device (vk_events.txt tells the first of them), %u for the queues of the game's device "
			"not being known, %u for a texture no image could be made of, %u for an image yet to be filled, %u for one the "
			"D3D12 device could not make ready; %u textures have no image now. Besides those, %u times what a mod had set "
			"was a texture of the game's own, and the draw was left with what the game has in the slot. Of the textures "
			"read where the D3D12 device "
			"has them, since the last line: %u were given an image of their own for being written again, %u times one was "
			"shown to a draw while evicted there, %u times one could not be made ready and was shown as it was; %ld "
			"submissions had nothing of the mods to execute while a resource was still being brought back, and had the "
			"game's submission wait for it by the fence of the D3D12 device all the same, which held that fence up for "
			"%.1f ms in all, each from the submission to the first look that found it reached%s. Since the last line the "
			"game's device was given the memory of %u textures to read them where the D3D12 device has them; %u it was to "
			"be given were not in the memory of the GPU yet at that time, which a draw waited for %u times and %.1f ms in "
			"all, and %u of them were not there in time and got an image of their own",
			missed[0] - last_missed[0], missed[4] - last_missed[4], missed[1] - last_missed[1], missed[2] - last_missed[2],
			missed[3] - last_missed[3],
			without_image, of_game - last_of_game, unshared - last_unshared, shown_evicted - last_shown_evicted, shown_stale - last_shown_stale,
			residency_waits - last_waits, (residency_wait_ticks - last_wait_ticks) * 1000.0 / frequency.QuadPart,
			residency_wait_fence ? "; one is still waited for" : "",
			shared[0] - last_shared[0], shared[1] - last_shared[1], shared[2] - last_shared[2],
			(shared_wait_ticks - last_shared_wait_ticks) * 1000.0 / frequency.QuadPart, shared[3] - last_shared[3]);
		memcpy(last_shared, shared, sizeof(shared));
		last_shared_wait_ticks = shared_wait_ticks;
		last_waits = residency_waits;
		last_wait_ticks = residency_wait_ticks;
		memcpy(last_missed, missed, sizeof(missed));
		last_of_game = of_game;
		last_unshared = unshared;
		last_shown_evicted = shown_evicted;
		last_shown_stale = shown_stale;

		Dx12PerfNote("  Noting the variables at a frame boundary: %.2f ms for %zu global ones, %.2f ms for %zu local ones of "
			"[Present], %.2f ms for %zu ini params, %.2f ms letting go of what was noted of %zu pools and %zu custom resources",
			(now.snapshot[0] - last.snapshot[0]) * ms, now.snapshot_globals,
			(now.snapshot[1] - last.snapshot[1]) * ms, now.snapshot_locals,
			(now.snapshot[2] - last.snapshot[2]) * ms, now.snapshot_params,
			(now.snapshot[3] - last.snapshot[3]) * ms, now.snapshot_pools, now.snapshot_resources);

		Dx12PerfNote("  Variables put back by what was written (dx12_note_written_variables = %d): %.0f writes noted for a frame; "
			"compared with all the variables %llu times, %llu variables differed%s%s, %llu frames wrote more than is noted. "
			"Keys, between [Present] and its post commands, wrote %llu variables since the last line, %llu of which stayed "
			"as the key left them where a command of the pictures alone had written them in [Present]. "
			"Submissions with draws of mods the GPU could not wait for, for a frame: %.2f by vkQueueSubmit2, %.2f of more "
			"than one batch, %.2f with semaphore values of the game's own. Frames of the game since the last line whose "
			"first picture came more than %u ms after their end: %llu; that had none when the next ended, and had what "
			"[Present] left for one run without: %llu",
			(int)G->dx12_note_written_variables, (now.written_noted - last.written_noted) * each,
			now.written_checked, now.written_differed, dx12_perf_differed[0] ? ", the first " : "", dx12_perf_differed,
			now.written_overflowed, now.input_written - last.input_written, now.input_stayed - last.input_stayed,
			(now.submit2_unchained - last.submit2_unchained) * each, (now.submit_many - last.submit_many) * each,
			(now.submit_valued - last.submit_valued) * each, (unsigned)(PresentTimeline::RECENT_TICKS / 1000),
			now.pictures_late - last.pictures_late, now.pictures_none - last.pictures_none);

		Dx12PerfNote("  Of the engine's time for draws, for a frame: %.2f ms telling it what the game has bound (%.0f times), "
			"%.2f ms bringing what the mods draw with to the game's device (%.0f times), %.2f ms recording their draws (%.0f times)",
			(now.timed[0] - last.timed[0]) * ms, (now.timed_count[0] - last.timed_count[0]) * each,
			(now.timed[1] - last.timed[1]) * ms, (now.timed_count[1] - last.timed_count[1]) * each,
			(now.timed[2] - last.timed[2]) * ms, (now.timed_count[2] - last.timed_count[2]) * each);

		for (const std::string &kinds : CommandListPerfKinds(tick_ms))
			Dx12PerfNote("  %s", kinds.c_str());

		// What timing the commands by kind takes shows in the frames that
		// have it against those that do not, and what a draw takes that is
		// in no command in what its lists leave of the engine's time for it
		const UINT64 timed_commands = now.list_commands[1] - last.list_commands[1];
		const UINT64 other_commands = now.list_commands[0] - last.list_commands[0];
		const double timed_ns = timed_commands ? (now.list_ticks[1] - last.list_ticks[1]) * tick_ms * 1e6 / timed_commands : 0;
		const double other_ns = other_commands ? (now.list_ticks[0] - last.list_ticks[0]) * tick_ms * 1e6 / other_commands : 0;
		const UINT64 draw_list_ticks = now.draw_list_ticks - last.draw_list_ticks;
		Dx12PerfNote("  A command of a command list took %.0f ns in the frames timed by kind (%llu commands) and %.0f ns in the "
			"others (%llu), so timing one takes about %.0f ns. Of the engine's time for draws, for a frame: %.2f ms in the "
			"commands of %.0f lists, which leaves %.1f microseconds a draw that are in no command",
			timed_ns, timed_commands, other_ns, other_commands, timed_commands && other_commands ? timed_ns - other_ns : 0,
			draw_list_ticks * ms, (now.draw_lists - last.draw_lists) * each,
			d.count[DX12_PERF_DRAWS] && d.ticks[DX12_PERF_DRAWS] > draw_list_ticks
				? (d.ticks[DX12_PERF_DRAWS] - draw_list_ticks) * tick_ms * 1000 / d.count[DX12_PERF_DRAWS] : 0);

		const std::string top = CommandListPerfTop(tick_ms);
		if (!top.empty())
			Dx12PerfNote("  [Present] at a frame boundary, of the commands of the section itself and by the ini: %s", top.c_str());
	}
	last = now;
	last_time = present_time;
	last_tsc = tsc;
	last_counter = counter;
	last_presents = presents;
	last_vk_frame = vk_frame;
	last_frame_no = G->frame_no;
	last_evictions = dx12_memory.evictions;
	last_restores = dx12_memory.restores;
	last_eviction_bytes = dx12_memory.eviction_bytes;
	last_restore_ticks = dx12_memory.restore_ticks;
	last_made = resources_made;
	last_gone = resources_gone;
	last_made_bytes = resources_made_bytes;
	last_gone_bytes = resources_gone_bytes;
	last_pools = copy_pool_stats;
	last_looks = unload_looks;
	last_looks_short = unload_looks_short;
}

// Whether it is the engine, the GPU or the memory that holds a game up shows
// only while it is held up, and the thread that could say is the one waiting.
// So a thread of its own looks once a second for the last present, and once
// there has been none for STALL_MS it writes to vk_events.txt who has the
// locks, where the fences are and what memory is left. It takes neither lock
// and waits for nothing: what it reads other threads write meanwhile, so the
// numbers of a line may be of two moments. A game that is paused, minimised or
// loading does not present either, which the lines cannot tell from one that
// hangs. Once for each time the presents stop, STALL_NOTES_MAX times in a run.
//
// A thread with a lock that is at nothing noted (Dx12ShimDoing) can be
// anywhere, and the one time a game hung for good it was. So the lines have
// where it is as well: its stack, as the module and the offset in it of each
// frame, to be looked up afterwards in the map of the build (qaqr/build.ps1
// leaves d3d11.map next to the DLL); what it took of the processor in the
// second after, which tells one that runs from one that waits; and for one that
// runs its stack again, which tells a loop from getting on slowly. While the
// presents stay away the top of the stack is noted again every STALL_AGAIN_MS,
// STALL_AGAIN_MAX times, and then that they are back.
const ULONGLONG STALL_MS = 5000;
const unsigned STALL_NOTES_MAX = 20;
const ULONGLONG STALL_AGAIN_MS = 10000;
const unsigned STALL_AGAIN_MAX = 6;
const USHORT STALL_FRAMES_MAX = 48, STALL_FRAMES_AGAIN = 8;
static std::atomic<ULONGLONG> stall_beat;
static std::atomic<DWORD> stall_beat_thread;
static HMODULE stall_watch_module;

struct StallStack {
	DWORD64 pc[STALL_FRAMES_MAX];
	USHORT count;
};

// A thread with a lock, for as long as the presents stay away
struct StallThread {
	DWORD id;
	HANDLE handle;
	// What it had taken of the processor, in 100 ns, when it was last looked
	// at (GetTickCount64)
	ULONGLONG kernel, user, sampled;
	bool timed;
};

// Where the thread is. It is suspended for that, and may have been in the
// middle of anything: with the lock of the heap or of the loader, which
// whatever is called here before it runs again must not need. So nothing is
// allocated and no module is looked up until then, only the addresses are
// kept. The unwinding reads the stack of the thread, which is checked to be
// memory that is there, and is given up at the first address that is not.
static bool stall_capture(HANDLE thread, StallStack *stack)
{
	MEMORY_BASIC_INFORMATION region;
	DWORD64 base, establisher, top = 0;
	PRUNTIME_FUNCTION function;
	void *handler_data;
	CONTEXT context;

	stack->count = 0;
	if (SuspendThread(thread) == (DWORD)-1)
		return false;
	context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	if (GetThreadContext(thread, &context)) {
		if (VirtualQuery((void*)context.Rsp, &region, sizeof(region)) && region.State == MEM_COMMIT
		    && !(region.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
			top = (DWORD64)region.BaseAddress + region.RegionSize;
		__try {
			while (stack->count < STALL_FRAMES_MAX && context.Rip) {
				stack->pc[stack->count++] = context.Rip;
				if ((context.Rsp & 7) || context.Rsp + 8 > top)
					break;
				function = RtlLookupFunctionEntry(context.Rip, &base, NULL);
				if (function) {
					RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler_data,
						&establisher, NULL);
				} else {
					// A function that calls none and keeps nothing
					context.Rip = *(const DWORD64*)context.Rsp;
					context.Rsp += 8;
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}
	ResumeThread(thread);
	return stack->count != 0;
}

// The addresses as module+offset, the innermost first. This DLL is told from
// the d3d11.dll of the system by [mods].
static std::string stall_frames(const StallStack *stack, USHORT frames)
{
	wchar_t path[MAX_PATH];
	HMODULE module, named = NULL;
	char name[80] = "", part[120];
	std::string text;
	USHORT i;

	for (i = 0; i < stack->count && i < frames; i++) {
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				(LPCWSTR)stack->pc[i], &module))
			module = NULL;
		if (module && module != named) {
			const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
			const wchar_t *slash = length && length < MAX_PATH ? wcsrchr(path, L'\\') : NULL;

			named = module;
			if (!slash || !WideCharToMultiByte(CP_UTF8, 0, slash + 1, -1, name, sizeof(name) - 8, NULL, NULL))
				strcpy_s(name, "a module");
			if (module == stall_watch_module)
				strcat_s(name, "[mods]");
		}
		if (module)
			sprintf_s(part, "%s%s+0x%llx", i ? " < " : "", name, stack->pc[i] - (DWORD64)module);
		else
			sprintf_s(part, "%s0x%llx", i ? " < " : "", stack->pc[i]);
		text += part;
	}
	if (stack->count > frames)
		text += " < ...";
	return text;
}

// What the thread has taken of the processor since it was last asked, and in
// how long. False the first time, and where that is not to be had.
static bool stall_times(StallThread *thread, ULONGLONG *kernel_ms, ULONGLONG *user_ms, ULONGLONG *wall_ms)
{
	FILETIME created, exited, kernel, user;
	const ULONGLONG now = GetTickCount64();
	const bool timed = thread->timed;
	ULONGLONG k, u;

	if (!GetThreadTimes(thread->handle, &created, &exited, &kernel, &user)) {
		thread->timed = false;
		return false;
	}
	k = (ULONGLONG)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime;
	u = (ULONGLONG)user.dwHighDateTime << 32 | user.dwLowDateTime;
	*kernel_ms = (k - thread->kernel) / 10000;
	*user_ms = (u - thread->user) / 10000;
	*wall_ms = now - thread->sampled;
	thread->kernel = k;
	thread->user = u;
	thread->sampled = now;
	thread->timed = true;
	return timed;
}

// More than a twentieth of the time on the processor is not a thread that waits
static bool stall_running(ULONGLONG kernel_ms, ULONGLONG user_ms, ULONGLONG wall_ms)
{
	return (kernel_ms + user_ms) * 20 >= max(wall_ms, 1ull);
}

// The threads that have the lock of the shim ([0]) and, if it is another, that
// of the engine ([1]), and one that is neither and is destroying what was left
// for when the lock of the shim was let go of ([2], see destroy_batch),
// opened where they are not the ones from before
const int STALL_THREADS = 3;

static void stall_holders(StallThread threads[STALL_THREADS], DWORD shim_owner, DWORD engine_owner, DWORD destroying)
{
	const DWORD owners[STALL_THREADS] = { shim_owner, engine_owner == shim_owner ? 0 : engine_owner,
		destroying == shim_owner || destroying == engine_owner ? 0 : destroying };

	for (int i = 0; i < STALL_THREADS; i++) {
		if (threads[i].id == owners[i])
			continue;
		if (threads[i].handle)
			CloseHandle(threads[i].handle);
		threads[i] = {};
		threads[i].id = owners[i];
		if (owners[i] && owners[i] != GetCurrentThreadId())
			threads[i].handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, owners[i]);
	}
}

// The section of the command list the thread with the lock is running. Its
// text is freed when the configuration is read again, by a thread that does
// not wait for this one: read with that in mind, and not used if it was.
static bool stall_list(wchar_t *section, size_t size)
{
	const LONG forgotten = shim_list_forgotten;
	const wchar_t *text = dx12_shim_list;
	size_t i = 0;

	if (!text)
		return false;
	__try {
		for (; i < size - 1 && text[i]; i++)
			section[i] = text[i];
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
	section[i] = 0;
	return shim_list_forgotten == forgotten;
}

// What the thread with the lock of the shim is at, for after "held by thread N"
static void stall_at(char *at, size_t size, DWORD shim_owner, ULONGLONG now)
{
	const char *doing = dx12_shim_doing;
	const ULONGLONG doing_since = dx12_shim_doing_since, list_since = dx12_shim_list_since;
	wchar_t section[96];
	char list[480] = "", name[400] = "";

	// Names of mods are in any script
	if (stall_list(section, ARRAYSIZE(section))
	    && WideCharToMultiByte(CP_UTF8, 0, section, -1, name, sizeof(name), NULL, NULL))
		sprintf_s(list, "%s the command list of [%s] for %llu ms", doing ? ", in" : ", which has been in", name,
			now > list_since ? now - list_since : 0);
	if (doing)
		sprintf_s(at, size, ", which has been %s for %llu ms%s", doing, now > doing_since ? now - doing_since : 0, list);
	else if (list[0])
		strcpy_s(at, size, list);
	else if (shim_owner)
		strcpy_s(at, size, ", at nothing that is noted");
	else
		at[0] = 0;
}

// What a thread of stall_holders is there for
static const char* stall_role(int which, DWORD shim_owner, DWORD engine_owner)
{
	return which == 2 ? "destroying without the lock of the D3D12 shim what was left for when it was let go of"
		: which ? "with the lock of the engine"
		: engine_owner == shim_owner ? "with the lock of the D3D12 shim and of the engine" : "with the lock of the D3D12 shim";
}

// For the end of the line that says who has the locks
static void stall_destroying(char *text, size_t size, DWORD destroying, ULONGLONG now)
{
	const ULONGLONG since = destroying_since;

	if (destroying)
		sprintf_s(text, size, "; thread %lu has been destroying what was left for when the lock of the D3D12 shim was let go of, "
			"without that lock, for %llu ms", destroying, now > since ? now - since : 0);
	else
		text[0] = 0;
}

// Where the threads are that have none of the locks and may be what the one
// with a lock waits for, or wait for it: the thread that presented last, and
// those waiting for the lock of the shim (shim_lock_waiting). The one time a
// game stopped for good, the thread with the lock was in the driver of the
// game's device, and where the thread the driver presents by was had to be
// guessed.
static void stall_others(const StallThread threads[STALL_THREADS])
{
	struct Other {
		DWORD id;
		bool presented, waiting;
	} others[LOCK_WAITERS_NOTED + 1];
	const DWORD presented = stall_beat_thread;
	unsigned count = 0, i, n;
	StallStack stack;
	HANDLE thread;

	for (n = 0; n <= LOCK_WAITERS_NOTED; n++) {
		const DWORD id = n ? (DWORD)shim_lock_waiting[n - 1] : presented;

		if (!id || id == GetCurrentThreadId() || id == threads[0].id || id == threads[1].id || id == threads[2].id)
			continue;
		for (i = 0; i < count && others[i].id != id; i++);
		if (i == count)
			others[count++] = { id, false, false };
		(n ? others[i].waiting : others[i].presented) = true;
	}

	for (i = 0; i < count; i++) {
		const char *what = others[i].presented && others[i].waiting ? "which presented last and is waiting for the lock of the D3D12 shim"
			: others[i].waiting ? "which is waiting for the lock of the D3D12 shim" : "which presented last";

		thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, others[i].id);
		if (thread && stall_capture(thread, &stack))
			Dx12EventNote("***   Thread %lu, %s, is at these %u addresses: %s", others[i].id, what, stack.count,
				stall_frames(&stack, STALL_FRAMES_MAX).c_str());
		else
			Dx12EventNote("***   Thread %lu, %s: where it is could not be read", others[i].id, what);
		if (thread)
			CloseHandle(thread);
	}
}

// Whether a thread has either lock, or is destroying what was left for when
// that of the shim was let go of
static bool note_stall(ULONGLONG beat, ULONGLONG now, unsigned note, StallThread threads[STALL_THREADS])
{
	MEMORYSTATUSEX system = { sizeof(system) };
	DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
	const DWORD shim_owner = (DWORD)(ULONG_PTR)shim_lock.OwningThread;
	const DWORD engine_owner = (DWORD)(ULONG_PTR)G->mCriticalSection.OwningThread;
	const DWORD destroying = (DWORD)destroying_thread;
	ULONGLONG kernel_ms, user_ms, wall_ms;
	StallStack stacks[STALL_THREADS], after;
	char at[600], took[280], destroys[200];
	int i;

	stall_at(at, sizeof(at), shim_owner, now);
	stall_destroying(destroys, sizeof(destroys), destroying, now);
	// What can take no time first: a call into the driver may not come back
	Dx12EventNote("*** Nothing presented for %.1f s, which a game that is paused, minimised or loading does not do either "
		"(stall %u of the %u noted in a run). The last present was by thread %lu. The lock of the D3D12 shim is held by "
		"thread %lu%s; the lock of the engine by thread %lu (0: by none)%s",
		(now - beat) / 1000.0, note, STALL_NOTES_MAX, stall_beat_thread.load(), shim_owner, at, engine_owner, destroys);
	VkModsNotePendingFree(destroying, now);

	// Where the threads with the locks are, before anything else is asked
	stall_holders(threads, shim_owner, engine_owner, destroying);
	for (i = 0; i < STALL_THREADS; i++) {
		stacks[i].count = 0;
		if (!threads[i].handle) {
			if (threads[i].id)
				Dx12EventNote("***   Thread %lu, %s, could not be opened to see where it is",
					threads[i].id, stall_role(i, shim_owner, engine_owner));
			continue;
		}
		stall_times(&threads[i], &kernel_ms, &user_ms, &wall_ms);
		if (!stall_capture(threads[i].handle, &stacks[i])) {
			Dx12EventNote("***   Thread %lu, %s: where it is could not be read", threads[i].id,
				stall_role(i, shim_owner, engine_owner));
			continue;
		}
		Dx12EventNote("***   Thread %lu, %s, is at these %u addresses, the innermost first, each as module+offset "
			"(d3d11.dll[mods] is this DLL, " VERSION_TAG_STR ", loaded at %p: the d3d11.map of its build has the functions "
			"by address): %s",
			threads[i].id, stall_role(i, shim_owner, engine_owner), stacks[i].count, stall_watch_module,
			stall_frames(&stacks[i], STALL_FRAMES_MAX).c_str());
	}
	stall_others(threads);

	GlobalMemoryStatusEx(&system);
	Dx12EventNote("***   Memory: %lu%% of the system's in use, %llu of %llu MB of commit left; %llu MB of private memory in the "
		"process; of mods on the D3D12 device %lld MB, %lld MB of that evicted",
		system.dwMemoryLoad, system.ullAvailPageFile >> 20, system.ullTotalPageFile >> 20, process_private_bytes() >> 20,
		(dx12_memory.texture_bytes + dx12_memory.buffer_bytes) >> 20, dx12_memory.evicted_bytes >> 20);

	Dx12EventNote("***   The fence of the D3D12 shim has reached %llu of the %llu signalled; of the resources asked to be "
		"brought into the memory of the GPU %llu of %llu are there; the last submission of the game made to wait for the "
		"fence on the GPU waits for %llu",
		fence->GetCompletedValue(), fence_signalled, residency_fence ? residency_fence->GetCompletedValue() : 0,
		residency_asked.load(), VkModsChainedFence());

	if (Dx12ShimProcessMemory(&memory))
		Dx12EventNote("***   GPU memory: %llu of %llu MB", memory.CurrentUsage >> 20, memory.Budget >> 20);

	// Whether they run or wait, by what they take of the processor in a second
	if (!threads[0].handle && !threads[1].handle && !threads[2].handle)
		return false;
	Sleep(1000);
	for (i = 0; i < STALL_THREADS; i++) {
		if (!threads[i].handle || !stall_times(&threads[i], &kernel_ms, &user_ms, &wall_ms))
			continue;
		const bool running = stall_running(kernel_ms, user_ms, wall_ms);
		const bool held = (i == 2 ? (DWORD)destroying_thread : (DWORD)(ULONG_PTR)(i ? G->mCriticalSection.OwningThread
			: shim_lock.OwningThread)) == threads[i].id;

		sprintf_s(took, "***   Thread %lu took %llu ms of the processor in the %llu ms since (%llu in the kernel, %llu in "
			"user code): it is %s%s", threads[i].id, kernel_ms + user_ms, wall_ms, kernel_ms, user_ms,
			running ? "running" : "waiting or blocked",
			held ? "" : i == 2 ? ", and is done destroying" : ", and no longer has the lock");
		// One that runs: whether it is where it was
		if (!running || !stacks[i].count || !stall_capture(threads[i].handle, &after))
			Dx12EventNote("%s", took);
		else if (after.count == stacks[i].count && !memcmp(after.pc, stacks[i].pc, after.count * sizeof(after.pc[0])))
			Dx12EventNote("%s, at the same %u addresses as before", took, after.count);
		else
			Dx12EventNote("%s, now at these %u addresses: %s", took, after.count, stall_frames(&after, STALL_FRAMES_MAX).c_str());
	}
	return true;
}

// The presents are still away: who has the locks by now, and the top of where
// they are. Not for a game that had no thread with a lock or destroying the
// last time and has none now, which is one that is paused or loading. Whether
// one has.
static bool note_stall_again(ULONGLONG beat, ULONGLONG now, unsigned again, StallThread threads[STALL_THREADS], bool held)
{
	const DWORD shim_owner = (DWORD)(ULONG_PTR)shim_lock.OwningThread;
	const DWORD engine_owner = (DWORD)(ULONG_PTR)G->mCriticalSection.OwningThread;
	const DWORD destroying = (DWORD)destroying_thread;
	ULONGLONG kernel_ms, user_ms, wall_ms;
	StallStack stack;
	char at[600], took[280], destroys[200];

	if (!held && !shim_owner && !engine_owner && !destroying)
		return false;
	stall_at(at, sizeof(at), shim_owner, now);
	stall_destroying(destroys, sizeof(destroys), destroying, now);
	Dx12EventNote("*** Still nothing presented, for %.1f s (look %u of the %u after the first). The lock of the D3D12 shim is "
		"held by thread %lu%s; the lock of the engine by thread %lu (0: by none)%s",
		(now - beat) / 1000.0, again, STALL_AGAIN_MAX, shim_owner, at, engine_owner, destroys);
	VkModsNotePendingFree(destroying, now);

	stall_holders(threads, shim_owner, engine_owner, destroying);
	for (int i = 0; i < STALL_THREADS; i++) {
		if (!threads[i].handle)
			continue;
		if (stall_times(&threads[i], &kernel_ms, &user_ms, &wall_ms))
			sprintf_s(took, "took %llu ms of the processor in the %llu ms since it was last looked at (%llu in the kernel, "
				"%llu in user code): it is %s", kernel_ms + user_ms, wall_ms, kernel_ms, user_ms,
				stall_running(kernel_ms, user_ms, wall_ms) ? "running" : "waiting or blocked");
		else
			strcpy_s(took, "was not looked at before");
		stall_capture(threads[i].handle, &stack);
		Dx12EventNote("***   Thread %lu, %s, %s. The innermost of its %u addresses: %s", threads[i].id,
			stall_role(i, shim_owner, engine_owner), took, stack.count, stall_frames(&stack, STALL_FRAMES_AGAIN).c_str());
	}
	return shim_owner || engine_owner || destroying;
}

static DWORD WINAPI stall_watch_thread(void *param)
{
	ULONGLONG noted = 0;
	unsigned notes = 0;

	while (notes < STALL_NOTES_MAX) {
		Sleep(1000);

		const ULONGLONG beat = stall_beat;
		ULONGLONG now = GetTickCount64(), looked;
		StallThread threads[STALL_THREADS] = {};
		unsigned again = 0;
		bool held;

		if (beat == noted || now < beat + STALL_MS)
			continue;
		noted = beat;
		held = note_stall(beat, now, ++notes, threads);

		// Until the next present, which may never come
		looked = GetTickCount64();
		while (stall_beat == beat) {
			Sleep(1000);
			now = GetTickCount64();
			if (stall_beat != beat || again == STALL_AGAIN_MAX || now - looked < STALL_AGAIN_MS)
				continue;
			looked = now;
			held = note_stall_again(beat, now, ++again, threads, held);
		}
		Dx12EventNote("*** Presenting again, after %.1f s without", (stall_beat - beat) / 1000.0);
		for (StallThread &thread : threads) {
			if (thread.handle)
				CloseHandle(thread.handle);
		}
	}
	FreeLibraryAndExitThread(stall_watch_module, 0);
}

// With the first present
static void watch_stalls()
{
	DXGI_QUERY_VIDEO_MEMORY_INFO memory;
	HANDLE thread;

	// Which looks the adapter up, before there is another thread to ask
	Dx12ShimProcessMemory(&memory);
	// The thread holds a reference on this DLL until it exits, as that of
	// Dx12WatchDevice does
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&stall_watch_thread, &stall_watch_module))
		return;
	thread = CreateThread(NULL, 0, stall_watch_thread, NULL, 0, NULL);
	if (!thread) {
		FreeLibrary(stall_watch_module);
		return;
	}
	CloseHandle(thread);
}

// [Rendering] dx12_stall_test_seconds, for trying what stall_watch_thread
// writes without a game that hangs: the 30th present keeps the lock for that
// many seconds once, asleep, or running in a loop where the number is below 0
static void stall_test()
{
	static bool done;
	const ULONGLONG until = GetTickCount64() + (ULONGLONG)abs(G->dx12_stall_test_seconds) * 1000;

	if (done || presents < 30)
		return;
	done = true;
	Dx12ShimDoing doing("keeping the lock for dx12_stall_test_seconds");
	if (G->dx12_stall_test_seconds > 0)
		Sleep(G->dx12_stall_test_seconds * 1000);
	while (GetTickCount64() < until)
		_mm_pause();
}

void Dx12ShimFramePresented()
{
	static bool watching;

	if (ShimNative())
		return;
	Dx12ReleaseRetiredRootSignatures();
	release_retired();
	residency_wait_over();
	present_time = GetTickCount64();
	stall_beat.store(present_time, std::memory_order_relaxed);
	stall_beat_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
	if (!watching) {
		watching = true;
		watch_stalls();
	}
	if (G->dx12_stall_test_seconds)
		stall_test();
	// Before anything is evicted: what it has copied is on the list
	if (dx12_check_merges || dx12_merge_checks)
		Dx12MergeCheckFrame();
	perf_line();
	if (!upload_big_idle.empty())
		release_idle_upload_buffers(fence->GetCompletedValue(), present_time);
	release_idle_upload_pages(fence->GetCompletedValue(), present_time);
	presents++;
	unload_idle();
	evict_idle();
	release_held_evictions();
	trim_spares();
}

static void pin_game_resource(Dx12GraphicsCommandList *list, ID3D12Resource *resource)
{
	if (Dx12ShimPin(list, resource))
		game_uses[resource].pending++;
}

static void pin_game_read(Dx12GraphicsCommandList *list, ID3D12Resource *resource)
{
	// The list still owns the first pin even if another object displaced it
	// in mPinned. Work recorded since that read may need a later fence.
	if (list->mShimReads.insert(resource).second)
		pin_game_resource(list, resource);
	else
		list->mShimFence = Dx12ShimPendingFence();
}

bool Dx12ShimUseOnGameList(ShimResource *resource, Dx12GraphicsCommandList *list)
{
	if (ShimNative() || !resource->resource || resource->foreign || pending_game_write(resource->resource, list)
	    || !prepare_transition(resource, false, false, nullptr, true))
		return false;
	Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);
	pin_game_read(list, resource->resource);
	return true;
}

// A saved ref is a weak key. Only a binding or a transition on this recording
// proves the game still needs the resource and establishes its state here.
ID3D12Resource *Dx12GameListResources::TransitionGameTexture(ID3D11Resource *texture, D3D12_RESOURCE_STATES state)
{
	auto *resource = ShimResourceOf(texture);
	if (!resource->foreign || resource->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D ||
	    list->mBundle || list->mInRenderPass || resource->desc.MipLevels != 1 || resource->desc.DepthOrArraySize != 1)
		return nullptr;
	auto *image = static_cast<ShimTexture2D*>(texture);
	auto *native = resource->present_queue ? resource->resource : image->dhash_source;
	Dx12ResourceInfo info;
	if (!native || (resource->present_queue ? resource->present_queue != shim.queue :
	    !Dx12GetResourceInfo(native, &info) || info.serial != image->dhash_serial))
		return nullptr;

	for (const auto &access : accesses)
		if (access.resource == native)
			return access.state == state && read_only(state) ? native : nullptr;
	const auto &bindings = list->mState;
	const UINT planes = ShimPlaneCount(resource);
	LONG before[2] = {DX12_STATE_UNKNOWN, DX12_STATE_UNKNOWN};
	if (!planes || planes > ARRAYSIZE(before))
		return nullptr;
	const auto &transitions = list->TextureTransitions(native, planes, image->dhash_placed);
	for (UINT plane = 0; plane < planes; plane++) {
		if (transitions.recorded & (1u << plane)) {
			before[plane] = transitions.states[plane];
		} else if (!bindings.targets_aliased || !image->dhash_placed) {
			if (bindings.has_depth_stencil && bindings.depth_stencil.resource == native &&
			    !(bindings.depth_stencil.size & (1u << plane)))
				before[plane] = D3D12_RESOURCE_STATE_DEPTH_WRITE;
			for (UINT i = 0; i < bindings.render_target_count; i++)
				if (bindings.render_targets[i].resource == native && bindings.render_targets[i].target.plane == plane)
					before[plane] = D3D12_RESOURCE_STATE_RENDER_TARGET;
		}
		if (before[plane] < 0)
			return nullptr;
	}
	accesses.push_back({native, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state});
	if (!resource->present_queue)
		Dx12ShimPin(list, native);
	const bool whole = planes == 1 || before[0] == before[1];
	for (UINT plane = 0; plane < (whole ? 1u : planes); plane++) {
		if ((before[plane] & state) == state)
			continue;
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Transition = {native, whole ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : plane, (D3D12_RESOURCE_STATES)before[plane], state};
		list->mOrig->ResourceBarrier(1, &barrier);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		restores.push_back(barrier);
	}
	return native;
}

Dx12GameListResources::~Dx12GameListResources()
{
	if (!restores.empty())
		list->mOrig->ResourceBarrier((UINT)restores.size(), restores.data());
	for (const auto &access : accesses) {
		if (!access.restore_common)
			continue;
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = { access.resource, access.subresource, access.state, D3D12_RESOURCE_STATE_COMMON };
		list->mOrig->ResourceBarrier(1, &barrier);
	}
}

bool Dx12GameListResources::Prepare(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	const bool write = !read_only(state);
	if (std::find(writes.begin(), writes.end(), resource) != writes.end()) {
		if (!write)
			list->mShimReads.insert(resource->resource);
		return true;
	}
	if (!write)
		return Dx12ShimUseOnGameList(resource, list);
	if (resource->foreign || (!overwrite && (pending_game_write(resource->resource, list)
	    || !ShimUploadShadow(resource, 0, UINT64_MAX)))
	    || !prepare_transition(resource, false, false, nullptr, true))
		return false;

	ID3D12Resource *old = resource->resource;
	if (std::any_of(accesses.begin(), accesses.end(), [&](const auto &access) { return access.resource == old; }))
		return false;

	// Promoted texture reads allow a preserving copy. Depth reads instead
	// transition back to COMMON on this list and cannot rely on promotion
	// for a preserving copy across lists.
	const bool depth = resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	if ((!depth && list->mShimReads.contains(old)) || game_list_uses(old, list)) {
		if ((depth && !overwrite) || !ShimRenameResource(resource, false))
			return false;
		if (!overwrite) {
			pin_game_read(list, old);
			list->mOrig->CopyResource(resource->resource, old);
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition = { resource->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
			list->mOrig->ResourceBarrier(1, &barrier);
		}
	}
	Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);
	pin_game_resource(list, resource->resource);
	if (resource->resource != old && !overwrite)
		game_uses[resource->resource].written = true;
	writes.push_back(resource);
	return true;
}

bool Dx12GameListResources::TransitionResource(ShimResource *backing, UINT subresource, D3D12_RESOURCE_STATES state)
{
	auto *resource = backing->resource;
	const bool promote = read_only(state) && !(backing->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	for (const auto &access : accesses) {
		if (access.resource == resource && access.subresource == subresource)
			return access.state == state || (promote && !access.restore_common);
	}

	if (!promote) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = { resource, subresource, D3D12_RESOURCE_STATE_COMMON, state };
		list->mOrig->ResourceBarrier(1, &barrier);
	}
	accesses.push_back({ resource, subresource, state, !promote });
	return true;
}

bool Dx12GameListResources::Transition(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	return Prepare(resource, state, overwrite)
		&& TransitionResource(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state);
}

bool Dx12GameListResources::TransitionView(const ShimView *view, D3D12_RESOURCE_STATES state)
{
	ShimResource *resource = view->resource;
	if (resource->foreign) {
		const bool color = state == D3D12_RESOURCE_STATE_RENDER_TARGET && view->kind == ShimView::RTV &&
			(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		const bool depth = state == D3D12_RESOURCE_STATE_DEPTH_WRITE && view->kind == ShimView::DSV &&
			(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		if ((!color && !depth) || !view->handle.ptr || view->read_only_planes)
			return false;
		auto *native = TransitionGameTexture(view->resource11, state);
		if (!native)
			return false;
		if (color)
			shim.device->CreateRenderTargetView(native, &view->desc12.rtv, view->handle);
		else
			shim.device->CreateDepthStencilView(native, &view->desc12.dsv, view->handle);
		return true;
	}
	if (is_buffer(resource))
		return Transition(resource, state);
	const auto &range = view->range;
	if (!range.planes || !range.slices || !range.mips || !Prepare(resource, state, false))
		return false;
	for (UINT plane = 0; plane < ShimPlaneCount(resource); plane++) {
		if (!(range.planes & (1u << plane)))
			continue;
		for (UINT slice = range.slice; slice < range.slice + range.slices; slice++) {
			UINT first = plane * texture_plane_size(resource) + slice * resource->desc.MipLevels + range.mip;
			for (UINT mip = 0; mip < range.mips; mip++)
				if (!TransitionResource(resource, first + mip, state))
					return false;
		}
	}
	return true;
}

void Dx12GameListResources::CommitWrites()
{
	const UINT64 frame = (UINT64)G->frame_no.load() + 1;
	for (ShimResource *resource : writes) {
		game_uses[resource->resource].written = true;
		resource->version++;
		resource->game_write_frame = frame;
	}
}

// Copies the shadow of a cpu_only buffer to where the game's lists can read
// it, bytes of it with the padding. alone is for a buffer of its own, where
// the contents start at the start of a resource.
static bool upload_for_game_lists(ShimResource *resource, UINT64 bytes, bool alone)
{
	UploadPage page;
	UINT64 start;
	BYTE *cpu;

	if (alone || bytes > GAME_UPLOAD_BLOCK_SIZE / 4) {
		if (!create_upload_buffer(bytes, &page))
			return false;
		start = 0;
	} else {
		if (!game_upload.buffer || game_upload.used + bytes > GAME_UPLOAD_BLOCK_SIZE) {
			if (!next_game_upload(&page))
				return false;
			if (game_upload.buffer) {
				if (game_upload_full.size() == GAME_UPLOAD_BLOCKS_KEPT) {
					game_upload_full.front().buffer->Release();
					game_upload_full.erase(game_upload_full.begin());
				}
				game_upload_full.push_back(game_upload);
			}
			game_upload = page;
		}
		page = game_upload;
		page.buffer->AddRef();
		start = game_upload.used;
		game_upload.used += bytes;
	}

	cpu = page.cpu + start;
	ShimReadShadow(resource);
	memcpy(cpu, resource->shadow.data(), resource->shadow.size());
	memset(cpu + resource->shadow.size(), 0, bytes - resource->shadow.size());

	if (resource->game_upload)
		resource->game_upload->Release();
	resource->game_upload = page.buffer;
	resource->game_upload_va = page.va + start;
	resource->game_upload_version = resource->version;
	return true;
}

// The shader-scope harness calls this through the Release PDB.
__declspec(noinline) UINT64 Dx12ShimGameBufferAddress(ID3D11Buffer *buffer, Dx12GraphicsCommandList *list, UINT *size)
{
	if (ShimNative())
		return 0;
	ShimResource *resource = ShimResourceOf(buffer);
	UINT64 bytes;

	if (!resource->cpu_only) {
		if (!Dx12ShimUseOnGameList(resource, list))
			return 0;
		*size = (UINT)min(resource->desc.Width, (UINT64)UINT_MAX);
		return resource->resource->GetGPUVirtualAddress();
	}

	bytes = (resource->shadow.size() + 255) & ~(UINT64)255;
	*size = (UINT)bytes;
	if (!bytes)
		return 0;

	if ((!resource->game_upload || resource->game_upload_version != resource->version)
	    && !upload_for_game_lists(resource, bytes, false))
		return 0;

	Dx12ShimPin(list, resource->game_upload);
	return resource->game_upload_va;
}

bool Dx12ShimGameBufferView(ID3D11Buffer *buffer, Dx12GraphicsCommandList *list, UINT stride, ID3D12Resource **view_resource,
		UINT64 *offset, UINT *size)
{
	if (ShimNative())
		return false;
	ShimResource *resource = ShimResourceOf(buffer);
	D3D11_BUFFER_DESC desc;
	UINT64 bytes;

	if (!stride)
		return false;

	if (!resource->cpu_only) {
		if (!Dx12ShimUseOnGameList(resource, list))
			return false;
		buffer->GetDesc(&desc);
		*view_resource = resource->resource;
		*offset = 0;
		*size = desc.ByteWidth;
		return true;
	}

	bytes = (resource->shadow.size() + 255) & ~(UINT64)255;
	if (!bytes)
		return false;

	if (!resource->game_upload || resource->game_upload_version != resource->version
	    || (resource->game_upload_va - resource->game_upload->GetGPUVirtualAddress()) % stride) {
		if (!upload_for_game_lists(resource, bytes, true))
			return false;
	}

	Dx12ShimPin(list, resource->game_upload);
	*view_resource = resource->game_upload;
	*offset = resource->game_upload_va - resource->game_upload->GetGPUVirtualAddress();
	*size = (UINT)resource->shadow.size();
	return true;
}

// -----------------------------------------------------------------------------
// Command list and fence

void Dx12ShimDeferRelease(IUnknown *object)
{
	object->AddRef();
	retired.push_back({ object, Dx12ShimPendingFence() });
}

static bool release_completed(std::deque<Retired> &entries, UINT64 completed)
{
	bool released = false;
	while (!entries.empty() && entries.front().fence <= completed) {
		IUnknown *object = entries.front().object;
		entries.pop_front();
		release_kept(object);
		released = true;
	}
	return released;
}

static bool release_foreign_pins(ForeignQueue *foreign, UINT64 completed)
{
	while (!foreign->uses.empty() && foreign->uses.front().fence <= completed) {
		end_game_use(foreign->uses.front().object, &GameUses::foreign);
		foreign->uses.pop_front();
	}
	return release_completed(foreign->retired, completed);
}

static bool reclaim_foreign_pins(ForeignQueue *foreign)
{
	if (!foreign->fence || foreign->retired.empty())
		return false;
	UINT64 completed = foreign->fence->GetCompletedValue();
	return completed != UINT64_MAX && completed >= foreign->retired.front().fence
		&& release_foreign_pins(foreign, completed);
}

bool Dx12ShimReclaimRetired()
{
	bool released = false;
	if (!retired.empty() && retired.front().fence <= last_shim_signal) {
		UINT64 completed = fence->GetCompletedValue();
		if (completed != UINT64_MAX)
			released = release_completed(retired, completed);
	}
	for (ForeignQueue *foreign : foreign_queues)
		released |= reclaim_foreign_pins(foreign);
	return released;
}

static void release_retired()
{
	UINT64 completed = fence->GetCompletedValue();

	release_completed(retired, completed);

	bool device_removed = completed == UINT64_MAX;
	for (auto entry = foreign_queues.begin(); entry != foreign_queues.end();) {
		ForeignQueue *foreign = *entry;
		bool gone = foreign->gone.load();
		if (!device_removed && foreign->retry_queue && !foreign->unsignalled.empty()
		    && GetTickCount64() >= foreign->retry_signal_after)
			signal_foreign_queue(foreign);
		UINT64 finished = device_removed ? UINT64_MAX
			: foreign->fence && !foreign->retired.empty() ? foreign->fence->GetCompletedValue() : 0;
		release_foreign_pins(foreign, finished);
		if (device_removed) {
			end_game_uses(&foreign->unsignalled, &GameUses::foreign);
			for (IUnknown *object : foreign->unsignalled)
				object->Release();
			foreign->unsignalled.clear();
		}
		// Releasing the last queue reference can wait for pending GPU work.
		if (foreign->unsignalled.empty() && foreign->retired.empty())
			foreign->retry_queue.Reset();
		if (gone || device_removed)
			set_queue_unordered(foreign, false);
		if ((!gone && !(foreign->owns_queue && !foreign->unordered))
		    || !foreign->retired.empty() || !foreign->unsignalled.empty()) {
			++entry;
			continue;
		}
		entry = foreign_queues.erase(entry);
		if (foreign->fence)
			foreign->fence->Release();
		if (foreign->owns_queue)
			foreign->queue->Release();
		delete foreign;
	}
}

static const GUID foreign_queue_guid = {0x6e272c1c, 0xd74b, 0x4c39, {0x93, 0x3e, 0xf9, 0x35, 0x81, 0x76, 0x7e, 0x60}};

static void foreign_queue_destroyed(void *context)
{
	auto *foreign = static_cast<ForeignQueue *>(context);
	Dx12ForgetQueueOrdering(foreign->queue);
	foreign->gone.store(true);
	dx12_draw_generation++;
}

static ForeignQueue* foreign_queue(ID3D12CommandQueue *queue)
{
	for (ForeignQueue *known : foreign_queues) {
		if (known->queue == queue && !known->gone.load())
			return known;
	}

	auto *foreign = new ForeignQueue();
	foreign->queue = queue;
	if (!Dx12NotifyDestruction(queue, foreign_queue_guid, foreign_queue_destroyed, foreign)) {
		queue->AddRef();
		foreign->owns_queue = true;
	}
	foreign_queues.push_back(foreign);
	return foreign;
}

UINT64 Dx12ShimPendingFence()
{
	if (ShimNative())
		return VkShimPendingValue();
	return fence_signalled + 1;
}

bool Dx12ShimFenceReached(UINT64 value)
{
	if (ShimNative())
		return VkShimValueReached(value);
	return fence->GetCompletedValue() >= value;
}

bool Dx12ShimSubmissionDiscarded(UINT64 value)
{
	return std::find(discarded.begin(), discarded.end(), value) != discarded.end();
}

// A wait the queue is not known to get past with what the queues were handed
// (Dx12QueueCanWait) is given up after this long with threads blocked on the
// lock: the signal it is behind may be one of theirs to hand. Without them
// it is a fence signalled where that is not seen, as by the CPU, and waited
// for as any other.
const DWORD UNREACHABLE_WAIT_MS = 100;
const DWORD UNREACHABLE_SLICE_MS = 10;

// With the lock held: waits for the fence of the shim to reach value, for up
// to 10 s, see UNREACHABLE_WAIT_MS
static HRESULT wait_for_value(UINT64 value, DWORD unreachable_ms, const wchar_t *what)
{
	static ULONGLONG last_logged;
	static unsigned given_up;
	char why[512] = "";
	bool early = false;
	HRESULT hr;

	UINT64 completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return DXGI_ERROR_DEVICE_REMOVED;
	if (completed >= value)
		return S_OK;

	bool reachable = Dx12QueueCanWait(NULL, fence, value);
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_GPU_WAIT, what);
	Dx12PerfScope perf(DX12_PERF_GPU_WAIT);
	Dx12ShimDoing doing(residency_wait_fence == value
		? "waiting for the GPU to have a resource of a mod back in its memory, which nothing was recorded for"
		: "waiting for the GPU to reach the fence of the D3D12 shim");

	hr = fence->SetEventOnCompletion(value, fence_event);
	if (SUCCEEDED(hr)) {
		const ULONGLONG deadline = GetTickCount64() + 10000;
		DWORD remaining = 10000, stuck = 0;
		for (;;) {
			DWORD slice = reachable ? remaining : min(remaining, UNREACHABLE_SLICE_MS);
			DWORD result = WaitForSingleObject(fence_event, slice);
			if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT) {
				hr = HRESULT_FROM_WIN32(GetLastError());
				break;
			}

			// A registration from an earlier timed-out wait can still signal this event.
			if (fence->GetCompletedValue() >= value)
				break;
			ULONGLONG now = GetTickCount64();
			if (now >= deadline)
				break;
			remaining = (DWORD)(deadline - now);
			if (result == WAIT_TIMEOUT && !reachable && !(reachable = Dx12QueueCanWait(NULL, fence, value))
			    && shim_lock_waiters && (stuck += slice) >= unreachable_ms) {
				given_up++;
				early = true;
				if (GetTickCount64() - last_logged >= 10000) {
					Dx12QueueCanWait(NULL, fence, value, why, sizeof(why));
					Dx12LogInfo("*** Gave up waiting %u times for the shim queue with threads waiting for its lock, "
						"which it may be behind: %s\n", given_up, why);
					Dx12EventNote("*** Gave up waiting for the GPU %u times, each after %lu ms with the lock of the D3D12 shim "
						"and threads waiting for that lock, which its queue may be behind: %s", given_up, unreachable_ms, why);
					last_logged = GetTickCount64();
					given_up = 0;
				}
				break;
			}
		}
	}
	completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX || (FAILED(hr) && FAILED(shim.device->GetDeviceRemovedReason())))
		return DXGI_ERROR_DEVICE_REMOVED;
	if (completed >= value)
		return S_OK;
	if (SUCCEEDED(hr))
		hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
	if (!early) {
		Dx12EventNote("*** Gave up waiting for the GPU, which the thread with the lock of the D3D12 shim did for 10 s unless the wait "
			"itself failed (0x%x): its fence has reached %llu of the %llu waited for, with %llu signalled",
			hr, completed, value, fence_signalled);
	}
	return hr;
}

// An allocator of the pool the GPU is done with, reset
static size_t free_allocator(std::vector<Allocator> *pool)
{
	UINT64 completed = fence->GetCompletedValue();
	Allocator allocator;
	size_t i;

	for (i = 0; i < pool->size(); i++) {
		if ((*pool)[i].fence <= completed)
			break;
	}
	if (i == pool->size()) {
		allocator.fence = 0;
		HRESULT hr = shim.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.allocator));
		if (SUCCEEDED(hr)) {
			pool->push_back(allocator);
		} else {
			// Recording to the allocator of an executing list is not an
			// option: the one the GPU gets to first is waited for. All
			// of them were submitted: the list that records to this pool
			// is not open.
			Dx12LogInfo("*** Failed to create a command allocator (0x%x), waiting for the GPU to finish with one\n", hr);
			size_t oldest = 0;
			for (i = 1; i < pool->size(); i++) {
				if ((*pool)[i].fence < (*pool)[oldest].fence)
					oldest = i;
			}
			if (pool->empty() || FAILED(hr = wait_for_value((*pool)[oldest].fence, 10000, L"for a command allocator to be free"))) {
				Dx12LogInfo("*** No command allocator to record to (0x%x)\n", hr);
				return SIZE_MAX;
			}
			i = oldest;
		}
	}
	(*pool)[i].allocator->Reset();
	return i;
}

static void open_list()
{
	list_used = true;
	if (list_open)
		return;

	current_allocator = free_allocator(&allocators);
	// Every caller records to the list it is given
	if (current_allocator == SIZE_MAX)
		DoubleBeepExit();
	shim_list->Reset(allocators[current_allocator].allocator, NULL);
	list_open = true;
	bound_view_heap = NULL;
	bound_sampler_heap = NULL;
	bound_compute_signature = NULL;
	bound_pipeline = NULL;
}

static void flush_barriers()
{
	if (pending_barriers.empty())
		return;
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_D3D12_BARRIER);
	shim_list->ResourceBarrier((UINT)pending_barriers.size(), pending_barriers.data());
	pending_barriers.clear();
}

static void add_barrier(const D3D12_RESOURCE_BARRIER &barrier)
{
	open_list();
	// Two of one resource go to separate calls, not to rely on one call
	// applying its barriers in order
	for (const D3D12_RESOURCE_BARRIER &pending : pending_barriers) {
		if (barrier_resource(pending) == barrier_resource(barrier)) {
			flush_barriers();
			break;
		}
	}
	pending_barriers.push_back(barrier);
}

ID3D12GraphicsCommandList* Dx12ShimList()
{
	open_list();
	Dx12GpuTimingShimLine(shim_list);
	flush_barriers();
	return shim_list;
}

void Dx12ShimSetComputeRootSignature(ID3D12RootSignature *signature)
{
	if (bound_compute_signature != signature) {
		shim_list->SetComputeRootSignature(signature);
		bound_compute_signature = signature;
	}
}

void Dx12ShimSetPipelineState(ID3D12PipelineState *pipeline)
{
	if (bound_pipeline != pipeline) {
		shim_list->SetPipelineState(pipeline);
		bound_pipeline = pipeline;
	}
}

ID3D12GraphicsCommandList* Dx12ShimEarlyList()
{
	if (early_open)
		return early_list;

	// Which is what submits it
	Dx12ShimList();
	current_early_allocator = free_allocator(&early_allocators);
	if (current_early_allocator == SIZE_MAX)
		return NULL;
	if (early_list) {
		early_list->Reset(early_allocators[current_early_allocator].allocator, NULL);
	} else if (FAILED(shim.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
			early_allocators[current_early_allocator].allocator, NULL, IID_PPV_ARGS(&early_list)))) {
		early_list = NULL;
		return NULL;
	} else {
		early_list->SetName(L"3DMigoto mods, early");
	}
	early_open = true;
	return early_list;
}

// A list that failed to close cannot be reset either. If no new one can be
// made, the old one keeps failing to close and is never executed.
static void replace_list(ID3D12GraphicsCommandList **list, ID3D12CommandAllocator *allocator, const wchar_t *name)
{
	ID3D12GraphicsCommandList *replacement;

	if (FAILED(shim.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, IID_PPV_ARGS(&replacement)))) {
		Dx12LogInfo("*** Failed to create a command list to replace '%S'\n", name);
		return;
	}
	replacement->Close();
	replacement->SetName(name);
	(*list)->Release();
	*list = replacement;
}

void Dx12ShimBeforeSubmit(void (*callback)())
{
	before_submit = callback;
}

// Fences of other devices the next submission waits for, see Dx12ShimWaitFence
static std::vector<std::pair<ID3D12Fence*, UINT64>> fence_waits;

void Dx12ShimWaitFence(ID3D12Fence *fence, UINT64 value)
{
	for (auto &wait : fence_waits) {
		if (wait.first == fence) {
			wait.second = max(wait.second, value);
			return;
		}
	}
	fence->AddRef();
	fence_waits.push_back({ fence, value });
}

static void release_fence_waits(bool wait)
{
	for (auto &entry : fence_waits) {
		if (wait && SUCCEEDED(shim.queue->Wait(entry.first, entry.second)))
			Dx12GpuTimingWaited(shim.queue, entry.first, entry.second, true);
		entry.first->Release();
	}
	fence_waits.clear();
}

void Dx12ShimSubmit(bool read_elsewhere)
{
	if (ShimNative())
		return VkShimSubmit();
	// With room on both sides for Dx12TimedExecution
	ID3D12CommandList *room[4], **lists = room + 1;
	UINT count = 0;
	HRESULT hr = S_OK, shim_hr;

	if (before_submit)
		before_submit();
	residency_wait_over();

	if (!list_used) {
		const UINT64 asked = residency_asked;

		// Nothing to execute is not nothing to wait for: a texture a Vulkan
		// game's device reads where this device has it (show_shared of
		// vk/VkDrawPath.cpp) is asked back into the memory of the GPU with
		// nothing recorded for it, and the game's submission waits for the
		// fence of this queue and no other. So the queue waits for what was
		// asked for and signals the fence after, as it does around a list.
		// What was noted for the submission being recorded goes by that
		// value, as it would have with a list that came to nothing.
		if (read_elsewhere && asked && residency_fence->GetCompletedValue() < asked) {
			Dx12ShimResidencyWait(shim.queue);
			signal_shim_queue(++fence_signalled);
			residency_waits++;
			if (!residency_wait_fence)
				QueryPerformanceCounter(&residency_wait_start);
			residency_wait_fence = fence_signalled;
		}
		// Nothing recorded since the last submission can be using
		// what was retired since
		if (!retired.empty() && fence->GetCompletedValue() >= fence_signalled) {
			for (Retired &entry : retired)
				release_kept(entry.object);
			retired.clear();
		}
		release_retired();
		return;
	}

	Profiling::Spike::Scope spike(Profiling::Spike::DX12_SUBMIT);
	Dx12PerfScope perf(DX12_PERF_SUBMIT);

	// By index: the first transition of a resource in a submission is
	// what adds it, which none of these is
	for (size_t i = 0; i < touched.size(); i++) {
		ShimResource *resource = touched[i];
		if (decays(resource))
			resource->state = D3D12_RESOURCE_STATE_COMMON;
		else
			Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);
		resource->promoted = false;
	}
	touched.clear();
	flush_barriers();

	if (early_open) {
		hr = early_list->Close();
		Dx12LogCloseFailure(early_list, hr);
		lists[count++] = early_list;
	}
	Dx12GpuTimingShimClose(shim_list, shim.queue, fence, fence_signalled + 1);
	shim_hr = shim_list->Close();
	Dx12LogCloseFailure(shim_list, shim_hr);
	lists[count++] = shim_list;
	if (FAILED(hr) || FAILED(shim_hr)) {
		// Executing a list that failed to close removes the device. The
		// shim list was recorded after the early one, so neither runs;
		// the fence is still signalled for what waits on it.
		Dx12ModsFaulted(FAILED(hr) ? hr : shim_hr);
		discarded.push_back(fence_signalled + 1);
		Dx12GpuTimingShimDiscarded(fence_signalled + 1);
		if (FAILED(hr))
			replace_list(&early_list, early_allocators[current_early_allocator].allocator, L"3DMigoto mods, early");
		if (FAILED(shim_hr))
			replace_list(&shim_list, allocators[current_allocator].allocator, L"3DMigoto mods");
		release_fence_waits(false);
	} else {
		Dx12ShimResidencyWait(shim.queue);
		release_fence_waits(true);
		Dx12TimedExecution timed(shim.queue, true, lists, count);
		shim.queue->ExecuteCommandLists(timed.count, timed.lists);
	}
	signal_shim_queue(++fence_signalled);
	allocators[current_allocator].fence = fence_signalled;
	if (early_open)
		early_allocators[current_early_allocator].fence = fence_signalled;
	early_open = false;
	list_open = false;
	list_used = false;
	dx12_shim_epoch++;

	retire_upload_pages();
	release_retired();
}

void Dx12ShimFlush()
{
	// Whatever the lists about to be executed depend on was recorded
	// before they were closed, by the threads the game had them from
	if (!list_used)
		return;

	Dx12ShimLock();
	if (dx12_shim)
		Dx12ShimSubmit();
	Dx12ShimUnlock();
}

HRESULT Dx12ShimSubmitAndWait(bool read_elsewhere)
{
	if (ShimNative())
		return VkShimSubmitAndWait();
	Dx12ShimSubmit(read_elsewhere);

	UINT64 completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return DXGI_ERROR_DEVICE_REMOVED;
	if (completed >= fence_signalled)
		return S_OK;

	HRESULT hr = last_shim_signal < fence_signalled ? signal_shim_queue(fence_signalled) : S_OK;
	if (SUCCEEDED(hr))
		hr = wait_for_value(fence_signalled, UNREACHABLE_WAIT_MS, L"for a mod to read back or a swap chain to resize");
	else if (fence->GetCompletedValue() == UINT64_MAX || FAILED(shim.device->GetDeviceRemovedReason()))
		hr = DXGI_ERROR_DEVICE_REMOVED;
	residency_wait_over();
	release_retired();
	if (SUCCEEDED(hr) || hr == DXGI_ERROR_DEVICE_REMOVED)
		return hr;
	Dx12LogInfo("*** Gave up waiting for the GPU to reach fence value %llu (0x%x)\n", fence_signalled, hr);
	return hr;
}

HRESULT Dx12ShimWait(UINT64 value, const wchar_t *what)
{
	return wait_for_value(min(value, fence_signalled), UNREACHABLE_WAIT_MS, what);
}

ID3D12Fence* Dx12ShimFence(UINT64 *signalled)
{
	if (signalled)
		*signalled = fence_signalled;
	return fence;
}

bool Dx12ShimEnsureSignal(UINT64 value)
{
	return last_shim_signal >= value ||
		(value <= fence_signalled && SUCCEEDED(signal_shim_queue(fence_signalled)));
}

bool Dx12ShimSetQueue(ID3D12CommandQueue *queue)
{
	if (ShimNative())
		return false;
	if (shim.queue == queue)
		return true;

	Dx12ShimSubmit();
	UINT64 completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return false;
	ForeignQueue *foreign = foreign_queue(queue);
	if (!signal_foreign_queue(foreign))
		return false;
	if (completed < fence_signalled) {
		if (last_shim_signal < fence_signalled && FAILED(signal_shim_queue(fence_signalled)))
			return false;
		if (!Dx12QueueCanWait(queue, fence, fence_signalled))
			return false;
		if (FAILED(Dx12QueueWait(queue, fence, fence_signalled)))
			return false;
		Dx12GpuTimingWaited(queue, fence, fence_signalled, true);
	}

	set_queue_unordered(foreign, false);
	queue->AddRef();
	ID3D12CommandQueue *previous = shim.queue;
	shim.queue = queue;
	if (completed < fence_signalled)
		retired.push_back({previous, fence_signalled});
	else
		previous->Release();
	return true;
}

static bool create_engine_host()
{
	shim.shim_device = new ShimDevice();
	shim.shim_context = new ShimContext();

	shim.hacker_device = new HackerDevice(shim.shim_device, shim.shim_context);
	// Not HackerContextFactory: frame analysis reads back what the game
	// renders in ways the shim has no answer to yet
	shim.hacker_context = new HackerContext(shim.shim_device, shim.shim_context);
	shim.hacker_device->SetHackerContext(shim.hacker_context);
	// The constructor leaves it uninitialised, and the engine takes
	// anything but NULL for a D3D11 swap chain
	shim.hacker_device->SetHackerSwapChain(NULL);
	shim.hacker_context->SetHackerDevice(shim.hacker_device);

	shim.hacker_device->Create3DMigotoResources();
	shim.hacker_context->Bind3DMigotoResources();
	if (reload_host_resources) {
		reload_host_resources = false;
		FrameReloadConfig();
	} else if (!G->constants_run)
		shim.hacker_context->InitIniParams();

	if (ShimNative()) {
		VkLogInfo("HackerDevice %p and HackerContext %p created on the native Vulkan shim\n",
			shim.hacker_device, shim.hacker_context);
	} else {
		Dx12LogInfo("HackerDevice %p and HackerContext %p created on the D3D11 shim of ID3D12Device %p, commands go to ID3D12CommandQueue %p\n",
			shim.hacker_device, shim.hacker_context, shim.device, shim.queue);
	}
	shim_created = true;
	if (!ShimNative())
		Dx12WatchDevice(shim.device);

	// The shader overrides were read before the game was known to be
	// D3D12, and are not read again at the first present when
	// config_initialization_delay says not to
	if (G->gConfigInitialized && !G->gReloadConfigPending && IniDx12HashesProvisional()) {
		Dx12LogInfo("Reloading the configuration for API-specific shader override hashes\n");
		G->gReloadConfigPending = true;
	}
	return true;
}

bool ShimCreateNativeHost(bool hardware_adapter)
{
	if (dx12_shim)
		return ShimNative();
	shim = {};
	shim.backend = DX12_SHIM_BACKEND_VULKAN;
	shim.hardware_adapter = hardware_adapter;
	dx12_shim = &shim;
	return create_engine_host();
}

void ShimDetachNativeHost()
{
	if (ShimNative()) {
		dx12_shim = nullptr;
		shim_created = false;
		reload_host_resources = true;
	}
}

bool Dx12ShimCreate(Dx12Device *device, Dx12CommandQueue *queue, bool hardware_adapter)
{
	// What fails before anything is left behind may not fail the next
	// time, with another queue or a device that has got over something:
	// tried again then, a second apart and not for ever
	const unsigned ATTEMPTS = 30;
	static unsigned attempts;
	static ULONGLONG again_at;
	Allocator allocator = {};
	UINT type;

	if (VkShimDeviceActive()) {
		static bool reported;
		if (!reported) {
			Dx12LogInfo("Vulkan device selected the native backend, skipping D3D12 shim creation\n");
			reported = true;
		}
		return false;
	}
	if (dx12_shim)
		return true;
	if (attempts >= ATTEMPTS || GetTickCount64() < again_at)
		return false;
	attempts++;
	again_at = GetTickCount64() + 1000;

	// A device wrapped before the game's D3D11 swap chain presented
	if (Dx12IsD3D11Game()) {
		Dx12LogInfo("The game presents with D3D11, leaving the D3D12 swap chain alone\n");
		Dx12EventNote("The engine is not set up on the D3D12 device: the game is taken to present with D3D11");
		attempts = ATTEMPTS;
		return false;
	}

	// Our objects are created on the original device: they are not the
	// game's, so nothing about them belongs in what the proxies record.
	shim.backend = DX12_SHIM_BACKEND_D3D12;
	shim.device = device->mOrig;
	shim.hardware_adapter = hardware_adapter;
	shim.queue = queue->mOrig;

	if (shim.queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
		Dx12LogInfo("*** The swap chain's queue is not a direct queue, mods will not be applied\n");
		Dx12EventNote("*** The engine cannot be set up on this queue of the D3D12 device, which is not a direct one (attempt %u of %u)",
			attempts, ATTEMPTS);
		return false;
	}

	// The driver may present through D3D12 before the Vulkan device is known.
	// Keep its fence shareable so Vulkan can use the same engine later.
	HRESULT fence_hr = shim.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
	if (FAILED(fence_hr))
		fence_hr = shim.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
	if (FAILED(fence_hr)
	    || FAILED(shim.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.allocator)))
	    || FAILED(shim.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.allocator, NULL, IID_PPV_ARGS(&shim_list)))) {
		Dx12LogInfo("*** Failed to create the command list for mods, they will not be applied\n");
		Dx12EventNote("*** The engine cannot be set up on the D3D12 device: no fence or command list for the mods, the device gives 0x%x "
			"(attempt %u of %u)", shim.device->GetDeviceRemovedReason(), attempts, ATTEMPTS);
		// Nothing is left of the attempt
		if (shim_list) {
			shim_list->Release();
			shim_list = NULL;
		}
		if (allocator.allocator)
			allocator.allocator->Release();
		if (fence) {
			fence->Release();
			fence = NULL;
		}
		return false;
	}
	shim_list->SetName(L"3DMigoto mods");
	fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
	allocators.push_back(allocator);
	list_open = true;

	shim.device->AddRef();
	shim.queue->AddRef();
	residency_init();

	for (type = 0; type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES; type++)
		pools[type].increment = shim.device->GetDescriptorHandleIncrementSize((D3D12_DESCRIPTOR_HEAP_TYPE)type);
	view_pages.increment = pools[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV].increment;
	sampler_pages.increment = pools[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER].increment;
	dx12_shim_view_increment = view_pages.increment;

	// Everything from here on finds the device through this
	dx12_shim = &shim;
	if (!Dx12ShimPipelineInit()) {
		dx12_shim = NULL;
		// With what was made above in place, which is not made twice
		attempts = ATTEMPTS;
		Dx12EventNote("*** The engine cannot be set up on the D3D12 device: its pipelines could not be made. No mods for this run");
		return false;
	}

	return create_engine_host();
}
