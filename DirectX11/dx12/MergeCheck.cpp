#include "MergeCheck.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <emmintrin.h>

#include "Bridge.h"
#include "ShimContext.h"
#include "ShimDevice.h"

#include "../globals.h"
#include "../CommandList.h"
#include "../vk/VkCommon.h"
#include "../vk/VkDrawPath.h"

int dx12_check_merges;
int dx12_check_merges_fault;
bool dx12_merge_checks;

// Texels a square is wide and high
const UINT SQUARE = 256;
// A texture this much a side or more is one put together of layers
const UINT64 SIDE_MIN = 1024;
// Frames of the engine after the copy at which it is read again
const UINT FRAMES_SOON = 60, FRAMES_LATE = 600;
// What the readback buffers with a copy the thread has yet to go through may
// take of the memory of the system: a quarter of what it has free, within
// these. A texture of 4096x2048 with four bytes a texel is 32 MB, and one
// [Present] has a dozen of them copied, each with up to ten layers as large,
// when a world loads with a team of such characters. The textures bound may
// bring it to three quarters of that, so that there is room left for what was
// copied and the copy of the ones after.
const UINT64 BYTES_LEAST = 512ull << 20, BYTES_MOST = 4096ull << 20;
// Buffers kept for the next copies, and for how long: making one of 32 MB
// takes 10-20 ms
const UINT64 POOL_BYTES_MOST = 768ull << 20;
const ULONGLONG POOL_IDLE_MS = 15000;
// Copies looked at whose first reads are not all through, and those kept in
// all, most of which only wait for the game's device to be given theirs
const size_t CHECKS_UNREAD_MOST = 48, CHECKS_MOST = 256;
// A texture copied to again within this many frames, this many times in a
// row, is one the mod puts together frame after frame, as with a page of its
// menu open: it is left alone until it has gone that long without
const UINT QUICK_FRAMES = 120, QUICK_TIMES = 3;
// Lines of copies that came out the same, squares told of one that did not
const unsigned SAME_LINES_MOST = 40;
const size_t SQUARES_TOLD_MOST = 32;
const ULONGLONG TALLY_MS = 30000;

static std::string text(const char *format, ...)
{
	char buffer[2048];
	va_list args;

	va_start(args, format);
	_vsnprintf_s(buffer, _TRUNCATE, format, args);
	va_end(args);
	return buffer;
}

// -----------------------------------------------------------------------------
// The squares of a texture

// How the first level of a texture lies in a buffer it was copied to
struct Layout {
	UINT width, height;
	DXGI_FORMAT format;
	// Rows of blocks of texels, the bytes of one, and from one to the next
	UINT rows;
	UINT64 row_size, row_pitch;
	// Texels a block is wide and high, 4 for the BC formats, and its bytes
	UINT block, block_bytes;

	bool same_shape(const Layout &other) const
	{
		return width == other.width && height == other.height && rows == other.rows && row_size == other.row_size
			&& block == other.block && block_bytes == other.block_bytes;
	}
};

struct Squares {
	UINT across = 0, down = 0;
	// 0 for a square of zeros, and never for another
	std::vector<UINT64> hash;
	// The mean of each byte of a texel, where a texel is four bytes: what a
	// square that is none of the textures read looks like all the same
	std::vector<UINT32> colour;
	// Of all the squares
	UINT64 whole = 0;
};

static inline UINT64 mix(UINT64 hash, UINT64 value)
{
	return _rotl64(hash ^ value, 27) * 0x9e3779b97f4a7c15ull;
}

static inline void hash_bytes(const BYTE *bytes, size_t count, UINT64 *hash, UINT64 *any)
{
	UINT64 h = *hash, a = *any, value;

	for (; count >= 8; count -= 8, bytes += 8) {
		memcpy(&value, bytes, 8);
		a |= value;
		h = mix(h, value);
	}
	if (count) {
		value = 0;
		memcpy(&value, bytes, count);
		a |= value;
		h = mix(h, value);
	}
	*hash = h;
	*any = a;
}

static inline void add_channels(const BYTE *bytes, size_t count, UINT64 sums[4])
{
	const __m128i low = _mm_set1_epi32(0xff), zero = _mm_setzero_si128();
	__m128i a = zero, b = zero, c = zero, d = zero;
	UINT i;

	for (; count >= 16; count -= 16, bytes += 16) {
		const __m128i texels = _mm_loadu_si128((const __m128i*)bytes);

		a = _mm_add_epi64(a, _mm_sad_epu8(_mm_and_si128(texels, low), zero));
		b = _mm_add_epi64(b, _mm_sad_epu8(_mm_and_si128(_mm_srli_epi32(texels, 8), low), zero));
		c = _mm_add_epi64(c, _mm_sad_epu8(_mm_and_si128(_mm_srli_epi32(texels, 16), low), zero));
		d = _mm_add_epi64(d, _mm_sad_epu8(_mm_srli_epi32(texels, 24), zero));
	}
	sums[0] += a.m128i_u64[0] + a.m128i_u64[1];
	sums[1] += b.m128i_u64[0] + b.m128i_u64[1];
	sums[2] += c.m128i_u64[0] + c.m128i_u64[1];
	sums[3] += d.m128i_u64[0] + d.m128i_u64[1];
	for (; count >= 4; count -= 4, bytes += 4) {
		for (i = 0; i < 4; i++)
			sums[i] += bytes[i];
	}
}

// By any thread
static void hash_squares(const BYTE *data, const Layout &layout, Squares *squares)
{
	// Blocks a square is wide and high, and the bytes of a row of them
	const UINT blocks = SQUARE / layout.block;
	const size_t bytes = (size_t)blocks * layout.block_bytes;
	const bool colour = layout.block == 1 && layout.block_bytes == 4;
	const UINT across = (layout.width + SQUARE - 1) / SQUARE, down = (layout.height + SQUARE - 1) / SQUARE;
	std::vector<UINT64> any((size_t)across * down), sums(colour ? (size_t)across * down * 4 : 0), texels(colour ? (size_t)across * down : 0);
	UINT row, x;
	size_t i;

	squares->across = across;
	squares->down = down;
	squares->hash.assign((size_t)across * down, 0x243f6a8885a308d3ull);
	for (row = 0; row < layout.rows; row++) {
		const BYTE *line = data + (size_t)row * layout.row_pitch;
		const size_t first = (size_t)(row / blocks) * across;

		for (x = 0; x < across; x++) {
			const size_t from = x * bytes, to = min(from + bytes, (size_t)layout.row_size);

			if (from >= to)
				break;
			hash_bytes(line + from, to - from, &squares->hash[first + x], &any[first + x]);
			if (colour) {
				add_channels(line + from, to - from, &sums[(first + x) * 4]);
				texels[first + x] += (to - from) / 4;
			}
		}
	}

	squares->whole = 0x452821e638d01377ull;
	squares->colour.assign(colour ? squares->hash.size() : 0, 0);
	for (i = 0; i < squares->hash.size(); i++) {
		if (!any[i])
			squares->hash[i] = 0;
		else if (!squares->hash[i])
			squares->hash[i] = 1;
		squares->whole = mix(squares->whole, squares->hash[i]);
		if (colour && texels[i]) {
			squares->colour[i] = (UINT32)((sums[i * 4] + texels[i] / 2) / texels[i])
				| (UINT32)((sums[i * 4 + 1] + texels[i] / 2) / texels[i]) << 8
				| (UINT32)((sums[i * 4 + 2] + texels[i] / 2) / texels[i]) << 16
				| (UINT32)((sums[i * 4 + 3] + texels[i] / 2) / texels[i]) << 24;
		}
	}
}

// -----------------------------------------------------------------------------
// Reading a texture back

struct Buffer {
	ID3D12Resource *resource;
	const BYTE *data;
	UINT64 size;
	ULONGLONG idle_since;
};

enum ReadState { READ_RECORDED, READ_HASHING, READ_DONE, READ_LOST };

// One copy of the first level of a texture to a readback buffer, and the
// squares of it once the thread got to it. The buffer is the read's until
// then: the list with the copy may not have been executed before.
struct Read {
	Buffer buffer = {};
	// Of the submission of the shim with the copy
	UINT64 fence = 0;
	Layout layout = {};
	std::atomic<int> state{ READ_RECORDED };
	Squares squares;
};
typedef std::shared_ptr<Read> ReadPtr;

// The lock of the three below, which the thread takes as well
static std::mutex work_lock;
static std::deque<ReadPtr> work;
static std::vector<Buffer> pool;
static bool worker;
// In buffers with a copy the thread is not through with
static std::atomic<UINT64> bytes_held;
// Reads whose copy the GPU may not have made yet
static std::vector<ReadPtr> recorded;
static bool not_zeroed_refused;
// What all of this takes, for the line of the tally: the most the buffers
// held at once, what the thread went through and how long it took, and the
// time with the lock held, for the copies and for looking at them once a
// present, in all and the longest of each
static UINT64 bytes_held_most;
static std::atomic<UINT64> bytes_hashed;
static std::atomic<LONGLONG> ticks_hashed;
static LONGLONG ticks_copied, ticks_copied_most, ticks_looked, ticks_looked_most;

// See BYTES_MOST
static UINT64 bytes_allowed(bool input)
{
	static ULONGLONG asked;
	static UINT64 allowed;
	const ULONGLONG now = GetTickCount64();
	MEMORYSTATUSEX memory = { sizeof(memory) };

	if (!allowed || now - asked >= 1000) {
		asked = now;
		allowed = GlobalMemoryStatusEx(&memory) ? min(max(memory.ullAvailPhys / 4, BYTES_LEAST), BYTES_MOST) : BYTES_LEAST;
	}
	return input ? allowed / 4 * 3 : allowed;
}

static LONGLONG ticks_now()
{
	LARGE_INTEGER now;

	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

static double ms_of(LONGLONG ticks)
{
	LARGE_INTEGER frequency;

	QueryPerformanceFrequency(&frequency);
	return ticks * 1000.0 / frequency.QuadPart;
}

// With work_lock held
static void pool_buffer(const Buffer &buffer)
{
	UINT64 total = buffer.size;

	for (const Buffer &kept : pool)
		total += kept.size;
	if (total > POOL_BYTES_MOST) {
		buffer.resource->Release();
		return;
	}
	pool.push_back(buffer);
	pool.back().idle_since = GetTickCount64();
}

static DWORD WINAPI hash_thread(void *module)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	for (;;) {
		ReadPtr read;
		{
			std::lock_guard<std::mutex> lock(work_lock);
			if (work.empty() || dx12_unloading) {
				worker = false;
				break;
			}
			read = work.front();
			work.pop_front();
		}
		const LONGLONG start = ticks_now();
		hash_squares(read->buffer.data, read->layout, &read->squares);
		ticks_hashed += ticks_now() - start;
		bytes_hashed += read->layout.row_size * read->layout.rows;
		{
			std::lock_guard<std::mutex> lock(work_lock);
			pool_buffer(read->buffer);
		}
		bytes_held -= read->buffer.size;
		read->buffer = {};
		read->state.store(READ_DONE);
	}
	FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
}

static void to_thread(const ReadPtr &read)
{
	std::lock_guard<std::mutex> lock(work_lock);
	HMODULE module;
	HANDLE thread;

	read->state.store(READ_HASHING);
	work.push_back(read);
	if (worker)
		return;
	// The thread holds a reference on this DLL until it exits, so an unload
	// cannot unmap the code it is running
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&hash_thread, &module))
		return;
	thread = CreateThread(NULL, 0, hash_thread, module, 0, NULL);
	if (!thread) {
		FreeLibrary(module);
		return;
	}
	CloseHandle(thread);
	worker = true;
}

static bool take_buffer(UINT64 bytes, Buffer *buffer)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	HRESULT hr = E_FAIL;
	void *data;

	{
		std::lock_guard<std::mutex> lock(work_lock);
		for (size_t i = 0; i < pool.size(); i++) {
			if (pool[i].size < bytes || pool[i].size - bytes > (4 << 20))
				continue;
			*buffer = pool[i];
			pool.erase(pool.begin() + i);
			return true;
		}
	}

	heap.Type = D3D12_HEAP_TYPE_READBACK;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = ShimAlign(bytes, 1 << 20);
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	*buffer = {};
	// Only what a copy wrote is read. Windows before 10 2004 refuses the flag.
	if (!not_zeroed_refused) {
		hr = dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&buffer->resource));
		if (FAILED(hr))
			not_zeroed_refused = true;
	}
	if (FAILED(hr) && FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&buffer->resource))))
		return false;
	if (FAILED(buffer->resource->Map(0, NULL, &data))) {
		buffer->resource->Release();
		return false;
	}
	buffer->data = (const BYTE*)data;
	buffer->size = desc.Width;
	return true;
}

static bool layout_of(ShimResource *resource, Layout *layout, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *placed)
{
	UINT64 row_size, total;
	UINT rows, across;

	if (resource->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D || !resource->resource || resource->foreign
	    || resource->desc.SampleDesc.Count != 1 || ShimPlaneCount(resource) != 1)
		return false;
	ShimFootprint(resource, placed, &rows, &row_size, &total);
	if (!rows || !row_size || !total || total == UINT64_MAX)
		return false;

	layout->width = (UINT)resource->desc.Width;
	layout->height = resource->desc.Height;
	layout->format = resource->desc.Format;
	layout->rows = rows;
	layout->row_size = row_size;
	layout->row_pitch = placed->Footprint.RowPitch;
	layout->block = placed->Footprint.Height / rows;
	if (!layout->block || SQUARE % layout->block)
		return false;
	across = (placed->Footprint.Width + layout->block - 1) / layout->block;
	if (!across || row_size % across)
		return false;
	layout->block_bytes = (UINT)(row_size / across);
	return true;
}

// For what a texture is not read
static const char *const OVER_BUDGET = "the reads waiting to be gone through took too much memory";
static const char *const NOT_READY = "the D3D12 device could not make it ready to be copied";

// Has the list of the shim copy the first level of the texture, as it is at
// this point of the list, to a buffer the thread reads once the list has been
// executed. None, with why, if that cannot be.
static ReadPtr record_read(ShimResource *resource, bool input, const char **why)
{
	D3D12_TEXTURE_COPY_LOCATION to = {}, from = {};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;
	ReadPtr read = std::make_shared<Read>();
	UINT64 bytes;

	*why = "it is not a texture of one sample and one plane that the mods own";
	if (!layout_of(resource, &read->layout, &placed))
		return NULL;
	bytes = (UINT64)placed.Footprint.RowPitch * read->layout.rows;
	*why = OVER_BUDGET;
	if (bytes_held.load() + bytes > bytes_allowed(input))
		return NULL;
	*why = "no readback buffer could be made";
	if (!take_buffer(bytes, &read->buffer))
		return NULL;
	*why = NOT_READY;
	if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE)) {
		std::lock_guard<std::mutex> lock(work_lock);
		pool_buffer(read->buffer);
		return NULL;
	}

	placed.Offset = 0;
	from.pResource = resource->resource;
	from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	to.pResource = read->buffer.resource;
	to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	to.PlacedFootprint = placed;
	Dx12ShimList()->CopyTextureRegion(&to, 0, 0, 0, &from, NULL);

	read->fence = Dx12ShimPendingFence();
	bytes_held += read->buffer.size;
	bytes_held_most = max(bytes_held_most, bytes_held.load());
	recorded.push_back(read);
	*why = NULL;
	return read;
}

static bool settled(const ReadPtr &read)
{
	return !read || read->state.load() >= READ_DONE;
}

static const Squares* squares_of(const ReadPtr &read)
{
	return read && read->state.load() == READ_DONE ? &read->squares : NULL;
}

// -----------------------------------------------------------------------------
// The copies looked at

struct Watch {
	enum Role { COPY, SOURCE, INPUT } role;
	// NULL once it is gone
	ShimResource *resource;
	// What it was then, to tell whether it still is. Not referenced.
	ID3D12Resource *d3d12;
	UINT64 version;
	// The register of the compute shader an input was bound at
	UINT slot;
	// The [Resource] section that had it
	std::string name;
	Layout layout;
	// The size and the format of the copy, so the same squares of bytes
	bool comparable;
	// When the copy was recorded, and some 60 frames later
	ReadPtr first, again;
	// Why there is no first
	const char *unread;
};

// A later look at the copy
struct Stage {
	bool started = false, done = false, skipped = false, differs = false;
	// It was out of the memory of the GPU when it was due, and is looked at
	// once something has brought it back
	bool waited = false;
	UINT frame = 0;
	ReadPtr read;
	const char *unread = NULL;
	// With dx12_check_merges = 2 the game's device, which had been given the
	// texture by then, reads its own image back as well: what it was asked
	// by, and how that came out
	bool vk_wanted = false, vk_asked = false;
	UINT64 vk_id = 0;
	enum { VK_NONE, VK_SAME, VK_DIFFERS, VK_UNREAD } vk = VK_NONE;
	std::string vk_said;
};

struct Check {
	UINT id = 0;
	// Of the engine, when the copy was recorded
	UINT frame = 0;
	Layout layout = {};
	std::string name, params, inputs;
	UINT64 params_hash = 0;
	// The first of IniParams as they were, x y z w of each
	std::vector<float> values;
	// The copy, what was copied, and then the textures bound
	std::vector<Watch> watches;

	// The copy has other contents by now, or none: why, and since when
	const char *ended = NULL;
	UINT ended_frame = 0;

	bool first_done = false, first_differs = false, first_lost = false;
	Stage soon, late, shown;
	// The frame the game's device was given it, 0 if it has not been
	UINT shown_frame = 0;
	bool shared = false;

	// Its line was written, and those of what it was put together of
	bool reported = false, described = false;
	bool others_differ = false, result_differs = false;
	std::string like, recent;
	bool faulted = false;
};

// What a composition came to the last time, by its name and what was bound
struct Recent {
	UINT id, frame;
	UINT64 params_hash, inputs_whole;
	std::vector<float> values;
	Squares squares;
};

struct History {
	UINT frame;
	UINT quick;
};

static std::vector<std::unique_ptr<Check>> checks;
// The one that looks at what the texture holds now
static std::unordered_map<ShimResource*, Check*> by_copy;
static std::unordered_map<ShimResource*, History> histories;
static std::map<std::string, Recent> recents;
// The reads of the textures bound that the list being recorded already has,
// with ShimResource::version of what they are of
static std::map<ShimResource*, std::pair<UINT64, ReadPtr>> list_reads;
static UINT64 list_reads_fence;
static UINT check_ids;

static struct {
	// Copies that were of the kind, and of those: looked at; not, for the
	// memory or the number of those waiting, or for being made over and
	// over; and how the ones looked at came out
	unsigned seen, checked, over_budget, too_many, quick, not_ready;
	unsigned same, differing, same_lines, ended_early, dropped;
} tally;
static bool tally_changed;

static bool still(const Watch &watch)
{
	return watch.resource && watch.resource->resource == watch.d3d12 && watch.resource->version == watch.version;
}

static std::string name_of(ID3D11Resource *resource)
{
	std::wstring section, file;
	char name[400] = "";

	if (!CustomResourceHolding(resource, &section, &file))
		return "a texture no [Resource] section holds";
	WideCharToMultiByte(CP_UTF8, 0, section.c_str(), -1, name, sizeof(name) - 1, NULL, NULL);
	return text("[%s]", name);
}

static std::string colour_of(const Squares &squares, size_t i)
{
	UINT32 colour;

	if (squares.colour.empty())
		return "";
	colour = squares.colour[i];
	return text("%u %u %u %u", colour & 0xff, colour >> 8 & 0xff, colour >> 16 & 0xff, colour >> 24);
}

// The squares that are not the same in the two
static std::vector<size_t> differing(const Squares &a, const Squares &b)
{
	std::vector<size_t> found;
	size_t i;

	for (i = 0; i < a.hash.size(); i++) {
		if (i >= b.hash.size() || a.hash[i] != b.hash[i])
			found.push_back(i);
	}
	return found;
}

// What a square with this checksum is, of all that was read when the copy was
// recorded but for the roles of the mask: those the square is of, or is told
// against
const UINT BUT_COPY = 1 << Watch::COPY, BUT_SOURCE = 1 << Watch::SOURCE;

static std::string holds(const Check &check, UINT64 hash, size_t i, UINT but)
{
	std::string found;

	if (!hash)
		return "zeros";
	for (const Watch &watch : check.watches) {
		const Squares *squares = watch.comparable ? squares_of(watch.first) : NULL;

		if (!squares || i >= squares->hash.size() || squares->hash[i] != hash || (but & 1 << watch.role))
			continue;
		if (!found.empty())
			found += " and ";
		if (watch.role == Watch::INPUT)
			found += text("what %s at cs-t%u has there", watch.name.c_str(), watch.slot);
		else if (watch.role == Watch::SOURCE)
			found += "what was copied (the texture the compute shader wrote) had there";
		else
			found += "what the copy had there right after it was made";
	}
	return found.empty() ? "none of what was read when it was put together" : found;
}

// Once for a copy that has anything differ: what it was put together of
static void describe(Check *check)
{
	std::string line;

	if (check->described)
		return;
	check->described = true;
	for (const Watch &watch : check->watches) {
		if (watch.role != Watch::INPUT)
			continue;
		line += text("%scs-t%u %s", line.empty() ? "" : ", ", watch.slot, watch.name.c_str());
		if (!watch.comparable)
			line += text(" (%u x %u, format %d: not of its size)", watch.layout.width, watch.layout.height, watch.layout.format);
		else if (!watch.first)
			line += text(" (not read: %s)", watch.unread ? watch.unread : "unknown");
	}
	Dx12EventNote("***   Merge check %u was put together of: %s. IniParams that were not 0: %s", check->id,
		line.empty() ? "no texture bound for the compute shader" : line.c_str(), check->params.empty() ? "none" : check->params.c_str());
}

// The lines of something that differs: what, and the squares with what they
// hold now and held before
static void say(Check *check, const char *what, const Squares &now, const Squares &before, const char *before_is,
		const std::vector<size_t> &bad, UINT but)
{
	size_t n, i;

	Dx12EventNote("*** Merge check %u, %s (%u x %u, format %d) put together in frame %u: %s, in %Iu of its %Iu squares of %u texels%s",
		check->id, check->name.c_str(), check->layout.width, check->layout.height, check->layout.format, check->frame, what,
		bad.size(), now.hash.size(), SQUARE, bad.size() > SQUARES_TOLD_MOST ? ", the first of which are" : "");
	describe(check);
	for (n = 0; n < bad.size() && n < SQUARES_TOLD_MOST; n++) {
		std::string colours;

		i = bad[n];
		if (!now.colour.empty() && i < before.colour.size())
			colours = text("; the bytes of a texel are %s on average, and were %s %s", colour_of(now, i).c_str(),
				colour_of(before, i).c_str(), before_is);
		Dx12EventNote("***   square %Iu,%Iu (texels from %Iu,%Iu) holds %s%s", i % now.across, i / now.across,
			i % now.across * SQUARE, i / now.across * SQUARE, holds(*check, now.hash[i], i, but).c_str(), colours.c_str());
	}
	tally_changed = true;
}

// For dx12_check_merges_fault: one square of the copy, or of what was copied,
// is given what the last texture bound that is as large holds there, with no
// write counted
static bool spoil(Check *check, size_t which, UINT x, UINT y)
{
	D3D12_TEXTURE_COPY_LOCATION to = {}, from = {};
	Watch &copy = check->watches[which];
	D3D12_BOX box;
	UINT64 version;

	for (size_t i = check->watches.size(); i-- > 2;) {
		Watch &watch = check->watches[i];

		if (!watch.comparable || !still(watch) || !still(copy))
			continue;
		version = copy.resource->version;
		if (!Dx12ShimTransition(watch.resource, D3D12_RESOURCE_STATE_COPY_SOURCE)
		    || !Dx12ShimTransition(copy.resource, D3D12_RESOURCE_STATE_COPY_DEST))
			return false;
		copy.resource->version = version;
		if (!still(copy))
			return false;
		box = { x * SQUARE, y * SQUARE, 0, (x + 1) * SQUARE, (y + 1) * SQUARE, 1 };
		from.pResource = watch.resource->resource;
		from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		to.pResource = copy.resource->resource;
		to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		Dx12ShimList()->CopyTextureRegion(&to, box.left, box.top, 0, &from, &box);
		Dx12EventNote("Merge check %u: dx12_check_merges_fault = %d has square %u,%u of %s given what cs-t%u holds there",
			check->id ? check->id : check_ids + 1, dx12_check_merges_fault, x, y, which ? "what was copied" : check->name.c_str(), watch.slot);
		return true;
	}
	return false;
}

static void end_check(Check *check, const char *why)
{
	auto found = by_copy.find(check->watches[0].resource);

	if (found != by_copy.end() && found->second == check)
		by_copy.erase(found);
	if (check->ended)
		return;
	check->ended = why;
	check->ended_frame = G->frame_no;
}

static void copied(const ShimState *state, ID3D11Resource *dst11, ID3D11Resource *src11)
{
	ShimResource *dst = ShimResourceOf(dst11), *src = ShimResourceOf(src11);
	const ShimStageState &stage = state->stages[DX12_STAGE_CS];
	const UINT frame = G->frame_no;
	const char *why = NULL;
	unsigned long bit;
	UINT word, mask, slot;
	size_t unread = 0, i;
	Layout layout;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;

	tally.seen++;
	tally_changed = true;
	dx12_merge_checks = true;

	// What looked at the texture before looked at what it no longer holds
	auto before = by_copy.find(dst);
	if (before != by_copy.end())
		end_check(before->second, "it was copied to again");

	const bool known = histories.count(dst) != 0;
	History &history = histories[dst];
	history.quick = known && frame - history.frame < QUICK_FRAMES ? history.quick + 1 : 0;
	history.frame = frame;
	if (history.quick >= QUICK_TIMES) {
		tally.quick++;
		return;
	}
	for (const auto &check : checks)
		unread += !check->first_done;
	if (unread >= CHECKS_UNREAD_MOST) {
		tally.too_many++;
		return;
	}

	auto check = std::make_unique<Check>();
	layout_of(dst, &layout, &placed);
	check->frame = frame;
	check->layout = layout;
	check->name = name_of(dst11);
	check->watches.push_back({ Watch::COPY, dst, dst->resource, dst->version, 0, check->name, layout, true });
	layout_of(src, &layout, &placed);
	check->watches.push_back({ Watch::SOURCE, src, src->resource, src->version, 0, "what was copied", layout,
		layout.same_shape(check->layout) });
	for (word = 0; word < ARRAYSIZE(stage.srv_mask); word++) {
		for (mask = stage.srv_mask[word]; _BitScanForward(&bit, mask); mask &= mask - 1) {
			const ShimView *view = ShimViewOf(stage.srvs[word * 32 + bit]);
			Watch watch = { Watch::INPUT };

			slot = word * 32 + bit;
			if (!view || !view->resource || view->resource == dst || view->resource == src
			    || view->resource->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
				continue;
			watch.resource = view->resource;
			watch.d3d12 = view->resource->resource;
			watch.version = view->resource->version;
			watch.slot = slot;
			watch.name = name_of(view->resource11);
			watch.layout = {};
			watch.layout.width = (UINT)view->resource->desc.Width;
			watch.layout.height = view->resource->desc.Height;
			watch.layout.format = view->resource->desc.Format;
			watch.comparable = layout_of(view->resource, &layout, &placed) && layout.same_shape(check->layout);
			if (watch.comparable)
				watch.layout = layout;
			check->inputs += text("%scs-t%u %s", check->inputs.empty() ? "" : ", ", slot, watch.name.c_str());
			check->watches.push_back(watch);
		}
	}

	// What was copied first, as it is the one a later line of the mod writes
	// again soonest, and the copy after what dx12_check_merges_fault does to it
	if (dx12_check_merges_fault == 4 && recents.count(check->name + " of " + check->inputs))
		check->faulted = spoil(check.get(), 1, 5, 3) && spoil(check.get(), 0, 5, 3);
	check->watches[1].first = record_read(src, false, &why);
	if (check->watches[1].first) {
		if (dx12_check_merges_fault == 1 && !check_ids)
			check->faulted = spoil(check.get(), 0, 2, 1);
		check->watches[0].first = record_read(dst, false, &why);
	}
	if (!check->watches[0].first) {
		// What was recorded of it is gone through and comes to nothing
		if (why == OVER_BUDGET)
			tally.over_budget++;
		else
			tally.not_ready++;
		return;
	}
	check->id = ++check_ids;

	if (list_reads_fence != Dx12ShimPendingFence()) {
		list_reads_fence = Dx12ShimPendingFence();
		list_reads.clear();
	}
	for (i = 2; i < check->watches.size(); i++) {
		Watch &watch = check->watches[i];

		if (!watch.comparable)
			continue;
		// A texture bound at two registers, or for the copy before this one
		// in the same list, is read once
		auto read = list_reads.find(watch.resource);
		if (read != list_reads.end() && read->second.first == watch.version) {
			watch.first = read->second.second;
			continue;
		}
		if (watch.resource->evicted || ShimNotReady(watch.resource)) {
			watch.unread = NOT_READY;
			continue;
		}
		watch.first = record_read(watch.resource, true, &watch.unread);
		if (watch.first)
			list_reads[watch.resource] = { watch.version, watch.first };
	}

	// All of IniParams the compute shader could have read, to tell this time
	// from another
	const size_t params = min(G->iniParams.size(), (size_t)128);
	check->params_hash = fnv_64_buf(G->iniParams.data(), params * sizeof(DirectX::XMFLOAT4));
	if (params)
		check->values.assign(&G->iniParams[0].x, &G->iniParams[0].x + params * 4);
	for (i = 0; i < params && check->params.size() < 1500; i++) {
		const float *value = &G->iniParams[i].x;

		for (slot = 0; slot < 4; slot++) {
			if (value[slot])
				check->params += text("%s%c%Iu=%g", check->params.empty() ? "" : " ", "xyzw"[slot], i, value[slot]);
		}
	}

	by_copy[dst] = check.get();
	checks.push_back(std::move(check));
	tally.checked++;
}

void Dx12MergeCheckCopied(const ShimState *state, ID3D11Resource *dst11, ID3D11Resource *src11)
{
	ShimResource *dst = ShimResourceOf(dst11), *src = ShimResourceOf(src11);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;
	Layout layout;
	LONGLONG ticks;

	// What a compute shader can write, copied to a texture of one layer that
	// is large: the result of a composition copied out
	if (!(src->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || dst->desc.DepthOrArraySize != 1
	    || dst->desc.Width < SIDE_MIN || dst->desc.Height < SIDE_MIN || !layout_of(dst, &layout, &placed)
	    || !layout_of(src, &layout, &placed))
		return;

	ticks = ticks_now();
	copied(state, dst11, src11);
	ticks = ticks_now() - ticks;
	ticks_copied += ticks;
	ticks_copied_most = max(ticks_copied_most, ticks);
}

void Dx12MergeCheckForget(ShimResource *resource)
{
	auto found = by_copy.find(resource);

	if (found != by_copy.end())
		end_check(found->second, "it was released");
	histories.erase(resource);
	list_reads.erase(resource);
	for (const auto &check : checks) {
		for (Watch &watch : check->watches) {
			if (watch.resource == resource)
				watch.resource = NULL;
		}
	}
}

void Dx12MergeCheckShown(ShimResource *resource, bool shared)
{
	auto found = by_copy.find(resource);

	if (found == by_copy.end() || found->second->shown_frame || resource->version != found->second->watches[0].version)
		return;
	found->second->shown_frame = max(G->frame_no.load(std::memory_order_relaxed), 1u);
	found->second->shared = shared;
}

// -----------------------------------------------------------------------------
// Looking at them, once a present

// Right after the copy: whether it is what was copied, how it compares with
// the textures bound, and with what the same composition came to before
static void compare_first(Check *check)
{
	const Squares *copy = squares_of(check->watches[0].first), *source = squares_of(check->watches[1].first);
	UINT64 inputs_whole = 0x13198a2e03707344ull;
	std::vector<size_t> bad;
	size_t zeros = 0, i;

	check->first_done = true;
	if (!copy || !source) {
		check->first_lost = true;
		return;
	}
	if (check->watches[1].comparable) {
		bad = differing(*copy, *source);
		if (!bad.empty()) {
			check->first_differs = true;
			say(check, "the copy is not what was copied, right after the copy", *copy, *source, "in what was copied", bad, BUT_COPY | BUT_SOURCE);
		}
	}

	// Which of its squares are as a texture bound has them: no telling a
	// wrong one by, but what a run that came out right has to compare with
	for (i = 0; i < source->hash.size(); i++)
		zeros += !source->hash[i];
	for (const Watch &watch : check->watches) {
		const Squares *squares = watch.role == Watch::INPUT && watch.comparable ? squares_of(watch.first) : NULL;
		size_t as = 0;

		if (watch.role != Watch::INPUT)
			continue;
		inputs_whole = mix(inputs_whole, squares ? squares->whole : watch.comparable ? 2 : 1);
		if (!squares)
			continue;
		for (i = 0; i < source->hash.size(); i++)
			as += source->hash[i] && source->hash[i] == squares->hash[i];
		if (as)
			check->like += text("%s%Iu as cs-t%u", check->like.empty() ? "" : ", ", as, watch.slot);
	}
	if (zeros)
		check->like += text("%s%Iu of zeros", check->like.empty() ? "" : ", ", zeros);

	// The same textures at the same registers with the same contents and the
	// same IniParams are to come to the same texture
	const std::string key = check->name + " of " + check->inputs;
	auto found = recents.find(key);
	if (found != recents.end()) {
		const Recent &recent = found->second;

		if (recent.inputs_whole == inputs_whole && recent.params_hash == check->params_hash) {
			bad = differing(*source, recent.squares);
			if (bad.empty()) {
				check->recent = text(", as in frame %u (check %u)", recent.frame, recent.id);
			} else {
				check->result_differs = true;
				say(check, text("what the compute shader wrote is not what it wrote of the same textures with the same contents and the "
					"same IniParams in frame %u (check %u)", recent.frame, recent.id).c_str(), *source, recent.squares, "then", bad,
					BUT_COPY | BUT_SOURCE);
				for (i = 0; i < bad.size() && i < SQUARES_TOLD_MOST; i++)
					Dx12EventNote("***   square %Iu,%Iu held %s then", bad[i] % source->across, bad[i] / source->across,
						holds(*check, bad[i] < recent.squares.hash.size() ? recent.squares.hash[bad[i]] : 1, bad[i], BUT_COPY | BUT_SOURCE).c_str());
			}
		} else {
			// Which of them, for whoever reads this to tell whether they are
			// any the compute shader reads
			std::string params;
			size_t told = 0;

			for (i = 0; i < check->values.size() || i < recent.values.size(); i++) {
				const float now = i < check->values.size() ? check->values[i] : 0, then = i < recent.values.size() ? recent.values[i] : 0;

				if (!memcmp(&now, &then, sizeof(now)))
					continue;
				if (told++ < 12)
					params += text("%s%c%Iu %g then and %g now", params.empty() ? "" : ", ", "xyzw"[i % 4], i / 4, then, now);
			}
			if (told > 12)
				params += text(" and %Iu more", told - 12);
			check->recent = text(", not to be compared with frame %u (check %u), from which %Iu of its squares differ: %s%s%s differ",
				recent.frame, recent.id, differing(*source, recent.squares).size(),
				recent.inputs_whole != inputs_whole ? "the contents of the textures bound" : "",
				recent.inputs_whole != inputs_whole && told ? " and " : "", told ? text("IniParams (%s)", params.c_str()).c_str() : "");
		}
	}
	if (recents.size() >= 512 && found == recents.end())
		recents.clear();
	Recent &kept = recents[key];
	kept.id = check->id;
	kept.frame = check->frame;
	kept.params_hash = check->params_hash;
	kept.inputs_whole = inputs_whole;
	kept.values = check->values;
	kept.squares = *source;
}

// Whether the stage has its read by now, started if it can be. Not if the copy
// is out of the memory of the GPU: bringing it back for this would have the
// run differ from one without the key more than it needs to.
static bool start(Check *check, Stage *stage, UINT frame)
{
	Watch &copy = check->watches[0];
	const char *why;

	if (stage->started || stage->skipped)
		return stage->started;
	if (check->ended) {
		stage->skipped = true;
		return false;
	}
	if (copy.resource->evicted || ShimNotReady(copy.resource)) {
		stage->waited = true;
		return false;
	}
	stage->read = record_read(copy.resource, false, &why);
	if (!stage->read) {
		// Next frame again
		if (why == OVER_BUDGET)
			return false;
		stage->unread = why;
	}
	stage->started = true;
	stage->frame = frame;
	// Always after it was first given it, which then says why not if not
	stage->vk_wanted = stage == &check->shown || (dx12_check_merges >= 2 && check->shown_frame && frame > check->shown_frame);
	return true;
}

// The copy as it is at a later stage against what it was right after it was
// made
static void compare_later(Check *check, Stage *stage, const char *when)
{
	const Squares *first = squares_of(check->watches[0].first), *now = squares_of(stage->read);
	std::vector<size_t> bad;

	stage->done = true;
	if (!first || !now)
		return;
	bad = differing(*now, *first);
	if (bad.empty())
		return;
	stage->differs = true;
	say(check, text("the copy is not what it was right after it was made, %s, %u frames after, with no write of it recorded "
		"(written %llu times then and now)", when, stage->frame - check->frame, check->watches[0].version).c_str(),
		*now, *first, "right after the copy", bad, BUT_COPY);
}

// What was copied and the textures bound, some 60 frames later: those have no
// reason to change either, and are in no memory the game's device was given
static void start_others(Check *check)
{
	const char *why;

	for (Watch &watch : check->watches) {
		if (watch.role == Watch::COPY || !watch.comparable || !squares_of(watch.first) || !still(watch) || watch.resource->evicted
		    || ShimNotReady(watch.resource))
			continue;
		watch.again = record_read(watch.resource, true, &why);
	}
}

static void compare_others(Check *check)
{
	for (Watch &watch : check->watches) {
		const Squares *first = squares_of(watch.first), *now = squares_of(watch.again);
		std::vector<size_t> bad;

		if (watch.role == Watch::COPY || !first || !now)
			continue;
		bad = differing(*now, *first);
		if (bad.empty())
			continue;
		check->others_differ = true;
		say(check, watch.role == Watch::SOURCE
			? "what was copied (the texture the compute shader wrote, which the game's device is not given) is not what it was "
				"when it was copied, some 60 frames after, with no write of it recorded"
			: text("%s at cs-t%u is not what it was when the texture was put together of it, some 60 frames after, with no "
				"write of it recorded", watch.name.c_str(), watch.slot).c_str(),
			*now, *first, "when the copy was made", bad, 0);
	}
}

static UINT vk_hashed_frame = UINT_MAX;

// What the game's device reads of the copy, against what the D3D12 device
// holds of it in the same frame: the stage has the read of that
static void look_at_game_device(Check *check, Stage *stage, UINT frame)
{
	const Squares *now = squares_of(stage->read);
	const BYTE *data = NULL;
	const char *why = NULL;
	std::vector<size_t> bad;
	Squares squares;
	Layout layout;
	int there;

	if (!stage->vk_wanted)
		return;
	if (!stage->vk_asked) {
		stage->vk_asked = true;
		stage->vk = Stage::VK_UNREAD;
		if (dx12_check_merges < 2) {
			stage->vk_said = "not read there: dx12_check_merges is not 2";
		} else if (!now || !still(check->watches[0])) {
			stage->vk_said = "not read there: the D3D12 device has no read of it to compare with";
		} else {
			// For dx12_check_merges_fault = 3, the second row of squares
			const UINT64 band = check->layout.row_size * (SQUARE / check->layout.block);
			const bool fault = dx12_check_merges_fault == 3 && check->id == 1 && stage == &check->shown;

			stage->vk_id = VkModsReadImage(check->watches[0].resource, check->watches[0].version,
				check->layout.row_size * check->layout.rows, band, fault ? band : 0, &why);
			if (!stage->vk_id)
				stage->vk_said = text("not read there: %s", why ? why : "unknown");
		}
	}
	if (!stage->vk_id)
		return;

	there = VkModsImageRead(stage->vk_id, &data);
	if (!there && frame - stage->frame < FRAMES_LATE)
		return;
	// One a present: this is with the lock held, in memory of the game's
	// device that no thread is to keep
	if (there > 0 && vk_hashed_frame == frame)
		return;
	if (there > 0) {
		vk_hashed_frame = frame;
		layout = check->layout;
		layout.row_pitch = layout.row_size;
		hash_squares(data, layout, &squares);
		bad = differing(squares, *now);
		if (bad.empty()) {
			stage->vk = Stage::VK_SAME;
			stage->vk_said = "read there as well, the same";
		} else {
			stage->vk = Stage::VK_DIFFERS;
			stage->vk_said = "read there as well, AND NOT THE SAME";
			say(check, text("the game's device reads other than the D3D12 device holds of it, %u frames after it was put together, "
				"%s", stage->frame - check->frame, check->shared ? "in the memory the two devices share"
				: "in the image of its own that it was copied to").c_str(),
				squares, *now, "as the D3D12 device holds it", bad, 0);
		}
	} else {
		stage->vk_said = there ? "not read there: the game's device could not copy it" : "not read there: it was not copied in 600 frames";
	}
	VkModsImageReadDone(stage->vk_id);
	stage->vk_id = 0;
}

static std::string stage_said(const Check *check, const Stage &stage, UINT wanted)
{
	const UINT after = stage.frame - check->frame;

	if (after > wanted + 2)
		return text("+%u%s", after, stage.waited ? " (out of the memory of the GPU until then)" : "");
	return text("+%u", wanted);
}

// The line of a copy looked at: all that came out the same, and what did not
static void report(Check *check, UINT frame)
{
	const bool differs = check->first_differs || check->soon.differs || check->late.differs || check->shown.differs
		|| check->soon.vk == Stage::VK_DIFFERS || check->late.vk == Stage::VK_DIFFERS || check->shown.vk == Stage::VK_DIFFERS
		|| check->others_differ || check->result_differs;
	std::string same, other, rest, there_same, there_other, there_rest;
	const Stage *stages[] = { &check->soon, &check->late };
	const UINT wanted[] = { FRAMES_SOON, FRAMES_LATE };
	size_t i;

	check->reported = true;
	if (check->first_lost)
		rest += "; the list with the first copies was not executed";
	else if (check->first_differs)
		other += "+0";
	else
		same += "+0";
	for (i = 0; i < ARRAYSIZE(stages); i++) {
		const std::string said = stage_said(check, *stages[i], wanted[i]);

		if (!stages[i]->done)
			continue;
		if (!squares_of(stages[i]->read))
			rest += text("; not read at %s: %s", said.c_str(), stages[i]->unread ? stages[i]->unread : "the list with the copy was not executed");
		else
			(stages[i]->differs ? other : same) += ((stages[i]->differs ? other : same).empty() ? "" : "/") + said;
		// And what the game's device read of its own at these
		if (stages[i]->vk == Stage::VK_SAME)
			there_same += (there_same.empty() ? "" : "/") + said;
		else if (stages[i]->vk == Stage::VK_DIFFERS)
			there_other += (there_other.empty() ? "" : "/") + said;
		else if (stages[i]->vk == Stage::VK_UNREAD)
			there_rest += text("; at %s %s", said.c_str(), stages[i]->vk_said.c_str());
	}
	if (check->ended) {
		rest += text("; %s in frame %u, %u frames after, and was not looked at from then on", check->ended, check->ended_frame,
			check->ended_frame - check->frame);
		tally.ended_early++;
	}

	std::string line = text("Merge check %u, %s (%u x %u, format %d) put together in frame %u of %s; IniParams %08x, result %016llx%s: ",
		check->id, check->name.c_str(), check->layout.width, check->layout.height, check->layout.format, check->frame,
		check->inputs.empty() ? "no texture bound for the compute shader" : check->inputs.c_str(),
		(UINT)(check->params_hash ^ check->params_hash >> 32), squares_of(check->watches[1].first) ? check->watches[1].first->squares.whole : 0,
		check->recent.c_str());
	if (!other.empty())
		line += text("checked, NOT THE SAME at %s frames%s", other.c_str(), same.empty() ? "" : text(", the same at %s", same.c_str()).c_str());
	else
		line += text("checked, same at %s frames", same.empty() ? "no" : same.c_str());
	if (check->shown.done) {
		line += text(" %s on the game's device (given it %u frames after, %s; %s%s%s%s)", check->shown.differs ? "and NOT THE SAME" : "and",
			check->shown.frame - check->frame, check->shared ? "in the memory the two devices share" : "copied to an image of its own",
			check->shown.vk_said.c_str(),
			there_same.empty() ? "" : text("; the same when read there again at %s", there_same.c_str()).c_str(),
			there_other.empty() ? "" : text("; NOT THE SAME when read there again at %s", there_other.c_str()).c_str(), there_rest.c_str());
	} else if (!check->ended) {
		line += check->shown_frame ? ", and yet to be read after the game's device was given it" : ", and not given to the game's device yet";
	}
	if (check->others_differ)
		line += "; what it was put together of CHANGED since";
	if (check->result_differs)
		line += "; NOT WHAT THE SAME COMPOSITION CAME TO BEFORE";
	line += rest;
	if (!check->like.empty())
		line += text("; squares of what was copied that a texture bound has too: %s", check->like.c_str());

	tally_changed = true;
	if (differs) {
		tally.differing++;
		Dx12EventNote("*** %s", line.c_str());
		return;
	}
	tally.same++;
	if (tally.same_lines < SAME_LINES_MOST) {
		tally.same_lines++;
		Dx12EventNote("%s%s", line.c_str(), tally.same_lines == SAME_LINES_MOST
			? ". No more lines of copies that came out the same in this run: they are counted" : "");
	}
}

// The line of one that the game's device was only given after its line
static void report_shown(Check *check)
{
	const bool differs = check->shown.differs || check->shown.vk == Stage::VK_DIFFERS;

	tally_changed = true;
	if (!differs && tally.same_lines >= SAME_LINES_MOST)
		return;
	tally.same_lines += !differs;
	tally.differing += differs;
	Dx12EventNote("%sMerge check %u, %s put together in frame %u: given to the game's device %u frames after, %s, and then %s what it was "
		"right after the copy was made; %s", differs ? "*** " : "", check->id, check->name.c_str(), check->frame,
		check->shown.frame - check->frame, check->shared ? "in the memory the two devices share" : "copied to an image of its own",
		check->shown.differs ? "NOT" : !squares_of(check->shown.read) ? "not read to tell whether it was" : "still",
		check->shown.vk_said.c_str());
}

// False once there is nothing left to look at
static bool advance(Check *check, UINT frame)
{
	Watch &copy = check->watches[0];
	bool firsts = true;

	if (!check->ended) {
		if (!copy.resource)
			end_check(check, "it was released");
		else if (copy.resource->resource != copy.d3d12)
			end_check(check, "it was given other memory for a write");
		else if (copy.resource->version != copy.version)
			end_check(check, "it was written again");
	}

	// What it held then is still told of, and nothing later is
	if (check->ended) {
		for (Stage *stage : { &check->soon, &check->late, &check->shown })
			stage->skipped |= !stage->started;
	}

	for (const Watch &watch : check->watches)
		firsts &= settled(watch.first);
	if (!check->first_done && firsts)
		compare_first(check);

	if (dx12_check_merges_fault == 2 && check->id == 1 && !check->faulted && !check->ended && frame - check->frame >= FRAMES_SOON / 2)
		check->faulted = spoil(check, 0, 3, 2) || true;

	if (frame - check->frame >= FRAMES_SOON && !check->soon.started && start(check, &check->soon, frame))
		start_others(check);
	if (check->soon.started && !check->soon.done && check->first_done && settled(check->soon.read)) {
		bool others = true;

		for (const Watch &watch : check->watches)
			others &= settled(watch.again);
		if (others)
			look_at_game_device(check, &check->soon, frame);
		if (others && !check->soon.vk_id) {
			compare_later(check, &check->soon, "some 60 frames after");
			compare_others(check);
		}
	}
	if (frame - check->frame >= FRAMES_LATE && (check->soon.started || check->soon.skipped))
		start(check, &check->late, frame);
	if (check->late.started && !check->late.done && check->first_done && settled(check->late.read)) {
		look_at_game_device(check, &check->late, frame);
		if (!check->late.vk_id)
			compare_later(check, &check->late, "some 600 frames after");
	}

	// The frame after the game's device was given it: whatever that device
	// did to have it is done or on its way, and the D3D12 device is read
	// first, by which time all it was to write is written
	if (check->shown_frame && frame > check->shown_frame)
		start(check, &check->shown, frame);
	if (check->shown.started && !check->shown.done && check->first_done && settled(check->shown.read)) {
		look_at_game_device(check, &check->shown, frame);
		if (!check->shown.vk_id)
			compare_later(check, &check->shown, "the frame after the game's device was first given it");
	}

	const bool soon = check->soon.done || check->soon.skipped, late = check->late.done || check->late.skipped;
	const bool shown = check->shown.done || check->shown.skipped || !check->shown.started;
	if (!check->reported && check->first_done && soon && late && shown) {
		report(check, frame);
		// The game's device may be given it much later, as for a character
		// of the team that is not out: the line of that follows then
		return !check->shown.done && !check->ended;
	}
	if (check->reported && check->shown.done) {
		report_shown(check);
		return false;
	}
	return !(check->reported && (check->ended || check->shown.skipped));
}

// Before it goes
static void forget_check(Check *check)
{
	end_check(check, "it is no longer looked at");
	for (Stage *stage : { &check->soon, &check->late, &check->shown }) {
		if (stage->vk_id)
			VkModsImageReadDone(stage->vk_id);
	}
}

static void tell_tally()
{
	static ULONGLONG told;
	const ULONGLONG now = GetTickCount64();

	// The first some time after the first copy
	if (tally_changed && !told)
		told = now;
	if (!tally_changed || now - told < TALLY_MS)
		return;
	told = now;
	tally_changed = false;
	Dx12EventNote("Merge checks so far: %u copies of a texture a compute shader wrote to one of %llu texels a side or more, %u looked at "
		"(%u came out the same, %u with something that is not, %u still looked at; %u were written again or released before frame +%u), "
		"%u not looked at: %u for the memory the reads took, %u for more than %Iu waiting to be read, %u of a texture copied to "
		"again and again, %u that could not be read, and %u given up for more than %Iu kept. With the lock held, %.1f ms went to "
		"having the copies read (%.1f ms the longest) and %.1f ms to looking at them (%.1f ms the longest present); the thread took "
		"%.0f ms for %llu MB, and the reads held %llu MB at most, of the %llu MB they may now",
		tally.seen, SIDE_MIN, tally.checked, tally.same, tally.differing, (unsigned)checks.size(), tally.ended_early, FRAMES_LATE,
		tally.over_budget + tally.too_many + tally.quick + tally.not_ready + tally.dropped, tally.over_budget, tally.too_many,
		CHECKS_UNREAD_MOST, tally.quick, tally.not_ready, tally.dropped, CHECKS_MOST,
		ms_of(ticks_copied), ms_of(ticks_copied_most), ms_of(ticks_looked), ms_of(ticks_looked_most),
		ms_of(ticks_hashed.load()), bytes_hashed.load() >> 20, bytes_held_most >> 20, bytes_allowed(false) >> 20);
}

void Dx12MergeCheckFrame()
{
	static bool told;
	const UINT frame = G->frame_no;
	const ULONGLONG now = GetTickCount64();
	const LONGLONG start = ticks_now();
	size_t kept = 0, i;
	bool pooled;

	if (!told && dx12_check_merges) {
		told = true;
		Dx12EventNote("Merge checks are on (dx12_check_merges = %d%s): the textures a mod puts together are read back when they are "
			"copied out, %u and %u frames later and when the game's device is first given them%s", dx12_check_merges,
			dx12_check_merges_fault ? text(", dx12_check_merges_fault = %d", dx12_check_merges_fault).c_str() : "",
			FRAMES_SOON, FRAMES_LATE, dx12_check_merges >= 2 ? ", there and from then on from its own image as well" : "");
	}

	// The copies the GPU has made go to the thread. Of a device that is
	// gone they hold nothing.
	const bool removed = Dx12ShimFenceReached(UINT64_MAX);
	for (const ReadPtr &read : recorded) {
		if (!removed && !Dx12ShimFenceReached(read->fence)) {
			recorded[kept++] = read;
			continue;
		}
		if (removed || Dx12ShimSubmissionDiscarded(read->fence)) {
			if (!removed) {
				std::lock_guard<std::mutex> lock(work_lock);
				pool_buffer(read->buffer);
			}
			bytes_held -= read->buffer.size;
			read->buffer = {};
			read->state.store(READ_LOST);
			continue;
		}
		to_thread(read);
	}
	recorded.resize(kept);

	kept = 0;
	for (i = 0; i < checks.size(); i++) {
		if (!advance(checks[i].get(), frame)) {
			forget_check(checks[i].get());
			continue;
		}
		if (kept != i)
			checks[kept] = std::move(checks[i]);
		kept++;
	}
	checks.resize(kept);
	// The oldest that only wait for the game's device to be given theirs
	for (i = 0; checks.size() > CHECKS_MOST && i < checks.size();) {
		if (!checks[i]->reported) {
			i++;
			continue;
		}
		forget_check(checks[i].get());
		checks.erase(checks.begin() + i);
		tally.dropped++;
	}
	if (!checks.empty() || !recorded.empty()) {
		const LONGLONG ticks = ticks_now() - start;

		ticks_looked += ticks;
		ticks_looked_most = max(ticks_looked_most, ticks);
	}
	tell_tally();

	{
		std::lock_guard<std::mutex> lock(work_lock);
		for (kept = 0, i = 0; i < pool.size(); i++) {
			if (now - pool[i].idle_since >= POOL_IDLE_MS)
				pool[i].resource->Release();
			else
				pool[kept++] = pool[i];
		}
		pool.resize(kept);
		pooled = !pool.empty() || !work.empty();
	}
	// A texture that was copied to once has its history for as long as it is
	// there, which is what keeps these being called
	dx12_merge_checks = !checks.empty() || !recorded.empty() || !histories.empty() || pooled || tally_changed;
}
