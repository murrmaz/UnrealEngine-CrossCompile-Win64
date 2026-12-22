// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include <dna3/DNA.h>
#include <dna3/types/Objects.h>
#include <dna3algo/Objects.h>
#include <n2io/PersistentId.h>

#include <cstddef>
#include <cstdint>
#include <vector>

// What the evaluation test and Source/RL5ExpectedOutputs, the generator built against the standalone
// library, share: the expected-outputs file layout and the inputs both sides feed. No engine header,
// so the generator compiles it as it is.
//
// The file is a Header, then caseCount times a Case followed by its frames, frameCount of them; a
// frame is, for each address space of kSpaces in order, a uint32 value count and that many floats,
// the instance's whole view of the space after the frame's evaluate. Little-endian, as written.
namespace rl5oracle
{

constexpr std::uint32_t kMagic = 0x58354C52u;
constexpr std::uint32_t kVersion = 3u;
constexpr std::uint32_t kFrameCount = 3u;

// rl5::AddressSpace values: Control, Transform, BlendShapeWeight, AnimatedMap.
constexpr std::uint8_t kSpaces[] = {0u, 1u, 2u, 3u};

struct Header
{
	std::uint32_t magic;
	std::uint32_t version;
	// The image the outputs were generated from: another image's outputs are not comparable.
	std::uint64_t imageSize;
	std::uint64_t imageHash;
	std::uint32_t caseCount;
	std::uint32_t frameCount;
};

// One rig, one single-lane instance at one LOD. The enumerators are rl5's values. The resolved
// fields are what rl5::Stats reported where the outputs were generated: a build or a machine that
// resolves the request to other kernels computes other bits by design.
struct Case
{
	std::uint8_t requestedInstructionSet;
	std::uint8_t resolvedInstructionSet;
	std::uint8_t resolvedFloatingPointType;
	std::uint8_t resolvedFloatingPointModel;
	std::uint8_t padding[4];
	std::uint32_t lod;
};

static_assert(sizeof(Header) == 32u, "the file layout has no implicit padding");
static_assert(sizeof(Case) == 12u, "the file layout has no implicit padding");

// Integer arithmetic alone, so every compiler computes the same bits.
inline std::uint32_t mix(std::uint32_t frame, std::uint32_t index, std::uint32_t salt)
{
	std::uint32_t x = frame * 0x9E3779B9u + index * 0x85EBCA6Bu + salt;
	x ^= x >> 16;
	x *= 0x7FEB352Du;
	x ^= x >> 15;
	x *= 0x846CA68Bu;
	x ^= x >> 16;
	return x;
}

// The value of raw control `index`, in the rig's control order, at `frame`: in [0, 1), by one exact
// conversion and one exact scaling.
inline float controlValue(std::uint32_t frame, std::uint32_t index)
{
	return static_cast<float>(mix(frame, index, 0x27D4EB2Fu) >> 8) * (1.0f / 16777216.0f);
}

// The rotation delta XYZW fed to joint `index`, in definedJoints order, at `frame`: one of four
// rotations of 49 to 74 degrees, its axis components permuted and negated by the hash. Literals
// alone, no arithmetic, so both sides hand the library the same floats.
inline void jointRotation(std::uint32_t frame, std::uint32_t index, float xyzw[4])
{
	static const float kRotations[4][4] = {
		{0.0909090909f, 0.1818181818f, 0.3636363636f, 0.9090909091f},
		{0.0769230769f, 0.1538461538f, 0.6153846154f, 0.7692307692f},
		{0.2f, 0.4f, 0.4f, 0.8f},
		{0.0666666667f, 0.2666666667f, 0.5333333333f, 0.8f},
	};
	const std::uint32_t hash = mix(frame, index, 0x165667B1u);
	const float* rotation = kRotations[hash & 3u];
	const std::uint32_t shift = (hash >> 2) % 3u;
	for (std::uint32_t axis = 0u; axis < 3u; ++axis)
	{
		const float component = rotation[(axis + shift) % 3u];
		xyzw[axis] = (((hash >> (4u + axis)) & 1u) != 0u) ? -component : component;
	}
	xyzw[3] = rotation[3];
}

// Every joint the image defines, fragment by fragment in table order: the joints both sides feed.
class JointCollector final : public dna3algo::ObjectEnumerator
{
public:
	bool visit(n2io::PersistentId id, const dna3algo::ObjectSlot& at) override
	{
		static_cast<void>(at);
		joints.push_back(id);
		return true;
	}

	std::vector<n2io::PersistentId> joints;
};

inline std::vector<n2io::PersistentId> definedJoints(const dna3::DNA& dna)
{
	JointCollector collector;
	for (const dna3::Fragment* fragment : dna.fragments())
	{
		dna3algo::definedObjects(*fragment, dna3::objects::Joint, &collector);
	}
	return collector.joints;
}

// FNV-1a, 64-bit.
inline std::uint64_t hashBytes(const void* bytes, std::size_t size)
{
	const unsigned char* at = static_cast<const unsigned char*>(bytes);
	std::uint64_t hash = 0xCBF29CE484222325ull;
	for (std::size_t i = 0u; i < size; ++i)
	{
		hash = (hash ^ at[i]) * 0x100000001B3ull;
	}
	return hash;
}

}  // namespace rl5oracle
