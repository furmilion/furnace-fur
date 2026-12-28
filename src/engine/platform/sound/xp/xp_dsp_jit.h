#pragma once

// Furnace build: no JIT back end. The frame driver always stays on the
// naive interpreter (xp_dsp_naive.cpp), so the dispatcher never
// produces a frame function. Upstream gearmulator selects a real
// back end (x86/arm64/wasm) through ../jitHost.h; the interface kept
// here (DspJitFrame / DspJitRun / DspJitDispatcher::acquire) is the
// one the original xp_dsp_jit.h declares.

#include "xp_dsp_program.h"
#include "xp_dsp_state.h"

#include <cstdint>

namespace xpLib
{
	// Run-time arguments of a compiled frame function. Index 0 is the first chip, 1 the linked partner.
	struct DspJitFrame
	{
		DspState* state[2] = {nullptr, nullptr};
		const DspParams* params[2] = {nullptr, nullptr};
		const DspMixerFrame* mixer[2] = {nullptr, nullptr}; // null: the deposits were hoisted, or there are none
		uint32_t* mixerBank[2] = {nullptr, nullptr};        // the IRAM bank the mixer deposits into this frame
		uint32_t* processingBank[2] = {nullptr, nullptr};   // the bank the program reads at memaddr 40-7f
		// Scratch of the generated code.
		uint64_t returnAddress = 0;
		uint32_t pc[2] = {0, 0};
		int32_t linkWord[2] = {0, 0};
		uint8_t linkFlag[2] = {0, 0};
		uint8_t portBusy[2] = {0, 0};
	};

	using DspJitRun = void (*)(const DspJitFrame*);

	class DspJitDispatcher
	{
	public:
		DspJitRun acquire(const uint64_t, const FlatProgram&, const FlatProgram*) { return nullptr; }
		void invalidate() {}
	};
} // namespace xpLib
