// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

namespace jasperengine::editor::scenegrid {

    constexpr int kMaxIntervalsPerAxis = 256;

    struct AxisRange {
        float spacing = 1.0f;
        long long first = 0;
        long long last = -1;
        int count = 0;
    };

    struct Plan {
        float halfExtent = 0.0f;
        float spacing = 1.0f;
        AxisRange x;
        AxisRange z;
    };

    inline float configuredSpacing(float spacing) {
        return std::isfinite(spacing) && spacing > 0.0f ? spacing : 1.0f;
    }

    inline float effectiveSpacing(float spacing, float halfExtent, int maxIntervals = kMaxIntervalsPerAxis) {
        const float configured = configuredSpacing(spacing);
        const float extent = std::isfinite(halfExtent) && halfExtent > 0.0f ? halfExtent : 0.0f;
        const double required = 2.0 * static_cast<double>(extent) / static_cast<double>(std::max(1, maxIntervals));
        if (!std::isfinite(required) || required <= static_cast<double>(configured)) return configured;
        const double multiple = std::ceil(required / static_cast<double>(configured));
        if (!std::isfinite(multiple)) return configured;
        const double effective = multiple * static_cast<double>(configured);
        if (!std::isfinite(effective) || effective > static_cast<double>(std::numeric_limits<float>::max())) return configured;
        return static_cast<float>(effective);
    }

    inline AxisRange axisRange(float spacing, float start, float end, int maxIntervals = kMaxIntervalsPerAxis) {
        AxisRange range;
        range.spacing = configuredSpacing(spacing);
        if (!std::isfinite(start) || !std::isfinite(end) || end < start) return range;
        const double division = static_cast<double>(range.spacing);
        const double minIndex = static_cast<double>(std::numeric_limits<long long>::min() / 2);
        const double maxIndex = static_cast<double>(std::numeric_limits<long long>::max() / 2);
        const double first = std::clamp(std::floor(static_cast<double>(start) / division), minIndex, maxIndex);
        double last = std::clamp(std::floor(static_cast<double>(end) / division), minIndex, maxIndex);
        if (last < first) last = first;
        const double maxLines = static_cast<double>(std::max(1, maxIntervals)) + 1.0;
        if (last - first + 1.0 > maxLines) last = first + maxLines - 1.0;
        range.first = static_cast<long long>(first);
        range.last = static_cast<long long>(last);
        range.count = static_cast<int>(range.last - range.first + 1);
        return range;
    }

    inline Plan makePlan(float spacing, float halfExtent, float offsetX, float offsetZ, int maxIntervals = kMaxIntervalsPerAxis) {
        Plan plan;
        const float extent = std::isfinite(halfExtent) && halfExtent > 0.0f ? halfExtent : 0.0f;
        const float x = std::isfinite(offsetX) ? offsetX : 0.0f;
        const float z = std::isfinite(offsetZ) ? offsetZ : 0.0f;
        plan.halfExtent = extent;
        plan.spacing = effectiveSpacing(spacing, extent, maxIntervals);
        plan.x = axisRange(plan.spacing, -extent + x, extent + x, maxIntervals);
        plan.z = axisRange(plan.spacing, -extent + z, extent + z, maxIntervals);
        return plan;
    }

}
