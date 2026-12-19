#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace PhysicsBench
{
	// Shared by the live hooks and the standalone benchmark. Keep these kernels
	// allocation-free; callers own all buffers and capacity management.
	template <typename Particle, typename Pose>
	inline void PrepareParticleBlend(
		Particle* particles,
		int32_t count,
		const Pose* poses,
		size_t poseCount,
		uint32_t step,
		float alpha,
		std::vector<int32_t>& blended)
	{
		blended.clear();
		for (int32_t i = 0; i < count; ++i)
		{
			Particle& p = particles[i];
			if (p.Id >= poseCount)
				continue;

			const Pose& pose = poses[p.Id];
			if (pose.step != step || pose.curr != p.Pos || pose.currVel != p.Vel || (pose.prev == pose.curr && pose.prevVel == pose.currVel))
				continue;

			p.Pos = pose.prev + (pose.curr - pose.prev) * alpha;
			p.Vel = pose.prevVel + (pose.currVel - pose.prevVel) * alpha;
			blended.push_back(i);
		}
	}

	template <typename Particle, typename Pose>
	inline void RestoreParticleBlend(Particle* particles, const Pose* poses, const std::vector<int32_t>& blended)
	{
		for (int32_t i : blended)
		{
			const Pose& pose = poses[particles[i].Id];
			particles[i].Pos = pose.curr;
			particles[i].Vel = pose.currVel;
		}
	}

	inline void InterpolateFloat3(const float* previous, const float* current, float alpha, float* output, size_t floatCount)
	{
		for (size_t i = 0; i < floatCount; ++i)
			output[i] = previous[i] + (current[i] - previous[i]) * alpha;
	}
}
