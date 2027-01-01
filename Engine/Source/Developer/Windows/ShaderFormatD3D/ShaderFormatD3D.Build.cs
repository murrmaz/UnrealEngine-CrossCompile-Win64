// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.IO;

[SupportedPlatforms(UnrealPlatformClass.Desktop)]
[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
[FileSetWatch("ShaderCacheCode", "**/*.h", "**/*.cpp", "**/*.inl")]
public class ShaderFormatD3D : ModuleRules
{
	public ShaderFormatD3D(ReadOnlyTargetRules Target) : base(Target)
	{
		if (!Target.bBuildWithEditorOnlyData)
		{
			throw new BuildException($"Unable to instantiate {Name} module for non-editor-only-data targets.");
		}

		PrivateIncludePathModuleNames.AddRange(
			new string[]
			{
				"D3D12RHI",
				"Shaders",
				"TargetPlatform",
			});

        PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"RenderCore",
				"ShaderPreprocessor",
				"ShaderBuild",
				"ShaderCompilerCommon",
				"HlslParser",
				}
			);

		// DXC
        if (Target.Platform == UnrealTargetPlatform.Win64)
        {
			string AmdAgsPath = Target.UEThirdPartySourceDirectory + "AMD/AMD_AGS/";
			PublicSystemIncludePaths.Add(AmdAgsPath + "inc/");  // For amd_ags.h, to get AGS_DX12_SHADER_INTRINSICS_SPACE_ID

			RuntimeDependencies.Add(Path.Combine(Target.UEThirdPartyBinariesDirectory, "Windows", "DirectX", Target.Architecture.WindowsLibDir, "d3dcompiler_47.dll"));

			AddEngineThirdPartyPrivateStaticDependencies(Target,
				"ShaderConductor",
				"ShaderConductorBinaries"
			);
        }

		else if (Target.Platform == UnrealTargetPlatform.Linux)
		{
			// Only DXC runs on Linux, so only shader model 6 is compiled there. The D3D headers are the ones DXC is built with.
			AddEngineThirdPartyPrivateStaticDependencies(Target, "ShaderConductor");

			string DirectXHeadersPath = Path.Combine(Target.UEThirdPartySourceDirectory, "ShaderConductor", "ShaderConductor", "External", "DirectXShaderCompiler", "external", "DirectX-Headers", "include");
			PublicSystemIncludePaths.Add(DirectXHeadersPath);
			PublicSystemIncludePaths.Add(Path.Combine(DirectXHeadersPath, "directx"));
			PublicSystemIncludePaths.Add(Path.Combine(DirectXHeadersPath, "wsl", "stubs"));
		}

		AddEngineThirdPartyPrivateStaticDependencies(Target, "AgilitySDK");

		// DXC API headers
		PublicSystemIncludePaths.Add(Path.Combine(Target.UEThirdPartySourceDirectory, "ShaderConductor", "ShaderConductor", "External", "DirectXShaderCompiler", "include"));
	}
}
