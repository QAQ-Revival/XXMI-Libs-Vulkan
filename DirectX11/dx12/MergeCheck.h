#pragma once

#include <d3d11.h>

// [Rendering] dx12_check_merges, for a run that is to say of itself where a
// texture a mod puts together went wrong.
//
// The modular mods make the textures of a body in [Present], each by copying a
// container to cs-u5, dispatching a compute shader that writes all of it from
// the layers at cs-t40 and up, and copying the result to a texture of its own
// that the draws then use. Now and then such a texture has come out with
// squares of 256 or 512 texels that hold something else, until the mod put it
// together again, and nothing told which of the steps had them: the dispatch,
// the copy, something writing the copy later, or only what the game's device
// reads of it.
//
// So with the key at 1, every copy out of a texture a compute shader can write
// to a texture of one layer and 1024 texels or more a side has, in the same
// list of the shim and right after it, the first level of what was copied, of
// the copy and of the textures bound for the compute shader that are as large
// copied to readback buffers. Of each, a thread of its own works out a
// checksum and the mean colour for every square of 256 texels once the GPU is
// done, and the copy is read again some 60 and 600 frames later and in the
// frame after the game's device was first given it; with the key at 2 that
// device's own image is read back then and at the later of these as well. What
// differs is written to
// vk_events.txt by square, with what the square holds now: what one of the
// textures bound has there, zeros, what was copied, or none of those.
//
// Everything here is with the lock of Bridge.h held unless it says otherwise.

struct ShimResource;
struct ShimState;

// The key: 0, 1, or 2 to read the image of the game's Vulkan device as well
extern int dx12_check_merges;
// [Rendering] dx12_check_merges_fault, for trying what is written without a
// run that goes wrong: 1 has the first copy looked at differ from what was
// copied in one square, which is given what the first texture bound holds
// there; 2 has it change like that 30 frames later, with no write counted; 3
// has what was read back from the game's device be zeros for a row of squares;
// 4 has what the compute shader wrote, and the copy with it, differ in one
// square the next time the same textures are put together to the same one.
extern int dx12_check_merges_fault;
// Whether anything is being looked at or kept: only then are the three below
// to be called
extern bool dx12_merge_checks;

// After ShimContext::CopyResource recorded the copy of one texture to another,
// with the key set
void Dx12MergeCheckCopied(const ShimState *state, ID3D11Resource *dst, ID3D11Resource *src);
// Once per present
void Dx12MergeCheckFrame();
// The resource is going
void Dx12MergeCheckForget(ShimResource *resource);
// The game's Vulkan device was given what the texture holds now: in the memory
// the D3D12 device has it in (shared), or by a copy to an image of its own
void Dx12MergeCheckShown(ShimResource *resource, bool shared);
