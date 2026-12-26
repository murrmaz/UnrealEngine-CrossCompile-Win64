// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Linq;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the MSVC installation advice of WindowsPlatform and the Visual Studio components that the Windows SDK config suggests
/// </summary>
[TestClass]
public class WindowsPlatformTests
{
	/// <summary>
	/// Regression guard: checks that the MSVC component name for x64 is "MSVC Build Tools v{major}.{minor} for x64/x86", with the major and minor of the first PreferredVisualCppVersions minimum of the Win64 SDK
	/// </summary>
	[TestMethod]
	public void MsvcComponentNameForX64NamesPreferredVersion()
	{
		VersionNumber preferredMsvcVersion = GetPreferredMsvcVersion();

		Assert.AreEqual($"MSVC Build Tools v{preferredMsvcVersion.Components[0]}.{preferredMsvcVersion.Components[1]} for x64/x86", WindowsPlatform.GetMsvcComponentName(UnrealArch.X64));
	}

	/// <summary>
	/// Regression guard: checks that the MSVC component name for arm64 is "MSVC Build Tools v{major}.{minor} for ARM64/ARM64EC", with the major and minor of the first PreferredVisualCppVersions minimum of the Win64 SDK
	/// </summary>
	[TestMethod]
	public void MsvcComponentNameForArm64NamesArm64AndArm64ec()
	{
		VersionNumber preferredMsvcVersion = GetPreferredMsvcVersion();

		Assert.AreEqual($"MSVC Build Tools v{preferredMsvcVersion.Components[0]}.{preferredMsvcVersion.Components[1]} for ARM64/ARM64EC", WindowsPlatform.GetMsvcComponentName(UnrealArch.Arm64));
	}

	/// <summary>
	/// Checks that the MSVC component name for x64 is "MSVC Build Tools v{major} for x64/x86" for a version with only the major of the first PreferredVisualCppVersions minimum of the Win64 SDK
	/// </summary>
	[TestMethod]
	public void MsvcComponentNameForMajorOnlyVersionNamesMajor()
	{
		VersionNumber majorOnlyVersion = new(GetPreferredMsvcVersion().Components[0]);

		Assert.AreEqual($"MSVC Build Tools v{majorOnlyVersion} for x64/x86", WindowsPlatform.GetMsvcComponentName(majorOnlyVersion, UnrealArch.X64));
	}

	/// <summary>
	/// Regression guard: checks that the minimum Visual Studio version string is "2026 " followed by MinimumVisualStudio2026Version of the Win64 SDK, and does not contain "2022"
	/// </summary>
	[TestMethod]
	public void MinimumVisualStudioVersionNamesVisualStudio2026()
	{
		VersionNumber? minimumVsVersion = GetWin64Sdk().GetVersionNumberFromConfig("MinimumVisualStudio2026Version");
		string minimumVsVersionString = WindowsPlatform.GetMinimumVisualStudioVersionString();

		Assert.IsNotNull(minimumVsVersion);
		Assert.AreEqual($"2026 {minimumVsVersion}", minimumVsVersionString);
		Assert.DoesNotContain("2022", minimumVsVersionString, StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that the Visual Studio 2026 components that the Windows SDK config suggests omit Microsoft.VisualStudio.Component.VC.Llvm.Clang
	/// </summary>
	[TestMethod]
	public void SuggestedComponentsOmitVisualStudioClang()
	{
		GetWin64Sdk();
		Assert.DoesNotContain("Microsoft.VisualStudio.Component.VC.Llvm.Clang", MicrosoftPlatformSDK.GetVisualStudioSuggestedComponents(VCProjectFileFormat.VisualStudio2026));
	}

	/// <summary>
	/// Gets the SDK of Win64, and ends the test as inconclusive on a host that does not load the Windows SDK config
	/// </summary>
	/// <returns>The SDK</returns>
	private static UEBuildPlatformSDK GetWin64Sdk()
	{
		UEBuildPlatformSDK? sdk = UEBuildPlatform.GetSDK(UnrealTargetPlatform.Win64);
		Assert.IsNotNull(sdk);
		if (!sdk.IsSdkAllowedOnHost)
		{
			Assert.Inconclusive($"The SDK config of {UnrealTargetPlatform.Win64} is only loaded on a host that allows its SDK");
		}
		return sdk;
	}

	/// <summary>
	/// Gets the minimum of the first PreferredVisualCppVersions range of the Win64 SDK
	/// </summary>
	/// <returns>The version</returns>
	private static VersionNumber GetPreferredMsvcVersion()
	{
		VersionNumber? preferredMsvcVersion = GetWin64Sdk().GetVersionNumberRangeArrayFromConfig("PreferredVisualCppVersions").FirstOrDefault()?.Min;
		Assert.IsNotNull(preferredMsvcVersion);
		return preferredMsvcVersion;
	}
}
