#pragma once

// A GPU's own hardware counters, read while a development build is measured
// (FrameDebugLink's "timing"): what each part of the GPU did a frame, as the
// GPU counted it. Packages that can read a GPU's counters (deki-mali for Arm
// Mali) add a source when they are linked in; nothing needs setting up in a
// scene, and nothing is read until a measurement asks.

#include "DekiRenderingPackage.h"

#include <cstdint>
#include <string>
#include <vector>

namespace DekiRendering
{

/// One thing counted, a frame: "Fragment cycles" 41234 "cycles".
struct GpuCounter
{
    std::string name;
    double value = 0.0;
    std::string unit;
};

class DEKI_RENDERING_API GpuCounterSource
{
public:
    virtual ~GpuCounterSource();

    /// Starts counting. False, with why in `error`, where this GPU's counters
    /// cannot be read here.
    virtual bool Start(std::string& error) = 0;
    virtual void Stop() = 0;

    /// What was counted since Start(), a frame, for `frames` frames of
    /// `pixels` pixels each; `gpu` gets the GPU's name.
    virtual bool Take(uint32_t frames, uint32_t pixels, std::string& gpu, std::vector<GpuCounter>& out) = 0;
};

DEKI_RENDERING_API void AddGpuCounterSource(GpuCounterSource* source);
DEKI_RENDERING_API void RemoveGpuCounterSource(GpuCounterSource* source);

/// The sources added, the first added first.
DEKI_RENDERING_API std::vector<GpuCounterSource*> GpuCounterSources();

}  // namespace DekiRendering
