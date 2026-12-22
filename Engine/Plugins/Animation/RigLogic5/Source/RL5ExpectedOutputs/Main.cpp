// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5EvaluationOracle.h"

#include <dna3algo/Validation.h>
#include <riglogic5/RigLogic.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

namespace
{

void append(std::vector<char>* out, const void* bytes, std::size_t size)
{
	const char* at = static_cast<const char*>(bytes);
	out->insert(out->end(), at, at + size);
}

// The frame's inputs, as the plugin's test feeds them: every raw control, then every joint's rotation
// delta, which the rig refuses for a joint a module writes.
void feed(rl5::RigInstance* instance, const rl5::ControlList& rawControls, const std::vector<rl5::PersistentId>& joints, std::uint32_t frame)
{
	std::uint32_t index = 0u;
	for (const rl5::PersistentId control : rawControls)
	{
		instance->setControl(0u, control, rl5oracle::controlValue(frame, index++));
	}
	for (std::size_t i = 0u; i < joints.size(); ++i)
	{
		float xyzw[4] = {};
		rl5oracle::jointRotation(frame, static_cast<std::uint32_t>(i), xyzw);
		instance->setTransform(0u, joints[i], rl5::fquat{xyzw[0], xyzw[1], xyzw[2], xyzw[3]});
	}
}

std::vector<float> spaces(const rl5::RigInstance& instance)
{
	std::vector<float> all;
	for (const std::uint8_t space : rl5oracle::kSpaces)
	{
		const auto values = instance.values(static_cast<rl5::AddressSpace>(space));
		all.insert(all.end(), values.begin(), values.end());
	}
	return all;
}

enum class Outcome
{
	Appended,
	// The inputs reach no output at this configuration and LOD: a comparison of it would hold no evaluation to anything.
	Still,
	Refused
};

// One case's record and frames, appended to `out` when its outputs move with the inputs: a value that
// differs between two frames at a position where an instance fed the same inputs and never evaluated
// holds one value in both.
Outcome appendCase(const rl5::DNA& dna,
                   const std::vector<rl5::PersistentId>& joints,
                   rl5::InstructionSet instructionSet,
                   std::uint32_t lod,
                   std::vector<char>* out)
{
	rl5::Configuration configuration;
	configuration.rotationType = rl5::RotationType::Quaternions;
	configuration.cpu.instructionSet = instructionSet;
	configuration.cpu.floatingPointType = rl5::FloatingPointType::HalfFloat;

	rl5::ScopedPtr<rl5::Modules> modules{rl5::Modules::builtins()};
	auto rig = rl5::makeScoped<rl5::RigLogic>(dna, *modules, &configuration);
	if (!rig)
	{
		return Outcome::Refused;
	}
	auto instance = rl5::makeScoped<rl5::RigInstance>(*rig, 1u);
	auto inputsOnly = rl5::makeScoped<rl5::RigInstance>(*rig, 1u);
	if (!instance->setLOD(0u, lod) || !inputsOnly->setLOD(0u, lod))
	{
		return Outcome::Refused;
	}

	const rl5::ActiveFeatures active = rig->configuration().active();

	rl5oracle::Case record = {};
	record.requestedInstructionSet = static_cast<std::uint8_t>(instructionSet);
	record.resolvedInstructionSet = static_cast<std::uint8_t>(active.instructionSet);
	record.resolvedFloatingPointType = static_cast<std::uint8_t>(active.floatingPointType);
	record.resolvedFloatingPointModel = static_cast<std::uint8_t>(active.floatingPointModel);
	record.lod = lod;

	std::vector<char> frames;
	std::vector<float> previousEvaluated;
	std::vector<float> previousInputsOnly;
	bool moved = false;
	const auto rawControls = rig->controls(rl5::ControlType::Raw);
	for (std::uint32_t frame = 0u; frame < rl5oracle::kFrameCount; ++frame)
	{
		feed(instance.get(), rawControls, joints, frame);
		feed(inputsOnly.get(), rawControls, joints, frame);
		rig->evaluate(instance.get());

		const rl5::RigInstance& outputs = *instance;
		for (const std::uint8_t space : rl5oracle::kSpaces)
		{
			const auto values = outputs.values(static_cast<rl5::AddressSpace>(space));
			const std::uint32_t count = static_cast<std::uint32_t>(values.size());
			append(&frames, &count, sizeof(count));
			append(&frames, values.data(), values.size() * sizeof(float));
		}

		const std::vector<float> evaluated = spaces(outputs);
		const std::vector<float> fed = spaces(*inputsOnly);
		for (std::size_t i = 0u; (frame != 0u) && (i < evaluated.size()); ++i)
		{
			moved = moved || ((std::memcmp(&evaluated[i], &previousEvaluated[i], sizeof(float)) != 0) &&
			                  (std::memcmp(&fed[i], &previousInputsOnly[i], sizeof(float)) == 0));
		}
		previousEvaluated = evaluated;
		previousInputsOnly = fed;
	}
	if (!moved)
	{
		return Outcome::Still;
	}
	append(out, &record, sizeof(record));
	append(out, frames.data(), frames.size());
	return Outcome::Appended;
}

}  // namespace

int main(int argc, char** argv)
{
	// --compact keeps a large rig's file small: LOD 0 alone.
	const bool compact = (argc == 4) && (std::strcmp(argv[1], "--compact") == 0);
	if ((argc != 3) && !compact)
	{
		std::cout << "usage: rl5-expected-outputs [--compact] <input.dna3> <output.rl5expected>" << std::endl;
		return 2;
	}
	const char* inputPath = argv[argc - 2];
	const char* outputPath = argv[argc - 1];

	std::ifstream input{inputPath, std::ios::binary};
	if (!input)
	{
		std::cout << "cannot read " << inputPath << std::endl;
		return 1;
	}
	const std::vector<char> image{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};

	auto dna = rl5::makeScoped<rl5::DNA>();
	const auto loaded = dna->load(image.data(), image.size());
	if (!loaded)
	{
		std::cout << "DNA load failed: " << dna3::statusName(loaded.status) << std::endl;
		return 1;
	}
	const rl5::DNA& loadedDNA = *dna;
	// What RigLogic::create assumes of the DNA; the walk gates each fragment at Structural first.
	if (!dna3algo::validate(loadedDNA))
	{
		std::cout << "dna3algo::validate reports an Error" << std::endl;
		return 1;
	}
	const std::vector<rl5::PersistentId> joints = rl5oracle::definedJoints(loadedDNA);

	std::uint32_t lodCount = 0u;
	{
		rl5::ScopedPtr<rl5::Modules> modules{rl5::Modules::builtins()};
		auto rig = rl5::makeScoped<rl5::RigLogic>(loadedDNA, *modules);
		if (!rig)
		{
			std::cout << "RigLogic creation failed" << std::endl;
			return 1;
		}
		lodCount = static_cast<std::uint32_t>(rig->lods().length());
	}

	// Named sets, never Any: each is a ceiling this build and machine resolve, recorded with the case.
	const rl5::InstructionSet instructionSets[] = {rl5::InstructionSet::Scalar,
	                                               rl5::InstructionSet::SSE,
	                                               rl5::InstructionSet::AVX,
	                                               rl5::InstructionSet::AVX512};

	std::vector<char> cases;
	std::uint32_t caseCount = 0u;
	// LOD 0 and the lowest LOD whose outputs still move, each where they do.
	std::uint32_t lowestMoving = 0u;
	std::vector<char> scratch;
	for (std::uint32_t lod = compact ? 0u : lodCount; (lod-- > 1u) && (lowestMoving == 0u);)
	{
		if (appendCase(loadedDNA, joints, rl5::InstructionSet::Scalar, lod, &scratch) == Outcome::Appended)
		{
			lowestMoving = lod;
		}
	}
	const std::uint32_t lods[] = {0u, lowestMoving};
	for (std::uint32_t i = 0u; i < ((lowestMoving != 0u) ? 2u : 1u); ++i)
	{
		for (const rl5::InstructionSet instructionSet : instructionSets)
		{
			const Outcome outcome = appendCase(loadedDNA, joints, instructionSet, lods[i], &cases);
			if (outcome == Outcome::Refused)
			{
				std::cout << "a case was refused" << std::endl;
				return 1;
			}
			caseCount += (outcome == Outcome::Appended) ? 1u : 0u;
			std::cout << "LOD " << lods[i] << ", instruction set " << static_cast<int>(instructionSet)
			          << ((outcome == Outcome::Appended) ? ": written" : ": the outputs stand still, left out") << std::endl;
		}
	}
	if (caseCount == 0u)
	{
		std::cout << "the inputs move no output of this rig" << std::endl;
		return 1;
	}

	rl5oracle::Header header = {};
	header.magic = rl5oracle::kMagic;
	header.version = rl5oracle::kVersion;
	header.imageSize = image.size();
	header.imageHash = rl5oracle::hashBytes(image.data(), image.size());
	header.caseCount = caseCount;
	header.frameCount = rl5oracle::kFrameCount;

	std::ofstream output{outputPath, std::ios::binary | std::ios::trunc};
	output.write(reinterpret_cast<const char*>(&header), sizeof(header));
	output.write(cases.data(), static_cast<std::streamsize>(cases.size()));
	if (!output)
	{
		std::cout << "cannot write " << outputPath << std::endl;
		return 1;
	}
	std::cout << outputPath << ": " << caseCount << " cases, " << (sizeof(header) + cases.size()) << " bytes" << std::endl;
	return 0;
}
