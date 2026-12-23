// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests for how <see cref="UBAExecutor"/> finds the compile actions of a build, and for the VsSdk metadata that it writes from the Win64 ones
/// </summary>
[TestClass]
public sealed class UBAExecutorTests
{
	/// <summary>
	/// Checks that the toolchain version 14.44.35207 gives 14.44.35207
	/// </summary>
	[TestMethod]
	public void VsSdkOfOneToolChainVersionIsThatVersion()
	{
		string? version = UBAExecutor.GetVsSdkVersion(["14.44.35207"]);

		Assert.AreEqual("14.44.35207", version);
	}

	/// <summary>
	/// Checks that the toolchain versions 14.38.33130, 14.44.35207 and 14.38.33130, in that order, give 14.44.35207
	/// </summary>
	[TestMethod]
	public void VsSdkOfTwoToolChainVersionsIsTheHigherOne()
	{
		string? version = UBAExecutor.GetVsSdkVersion(["14.38.33130", "14.44.35207", "14.38.33130"]);

		Assert.AreEqual("14.44.35207", version);
	}

	/// <summary>
	/// Checks that an empty toolchain version, the toolchain version 14.44.35207 and the unparsable toolchain version unknown, in that order, give 14.44.35207
	/// </summary>
	[TestMethod]
	public void VsSdkSkipsEmptyAndUnparsableToolChainVersions()
	{
		string? version = UBAExecutor.GetVsSdkVersion(["", "14.44.35207", "unknown"]);

		Assert.AreEqual("14.44.35207", version);
	}

	/// <summary>
	/// Checks that no compile action gives no version
	/// </summary>
	[TestMethod]
	public void VsSdkIsNullWithoutCompileActions()
	{
		string? version = UBAExecutor.GetVsSdkVersion([]);

		Assert.IsNull(version);
	}

	/// <summary>
	/// Checks that a compile action wrapped in two linked actions, as a build of more than one target wraps it, gives back that compile action
	/// </summary>
	[TestMethod]
	public void InnermostActionUnwrapsNestedLinkedActions()
	{
		Action compileAction = new(ActionType.Compile);
		LinkedAction mergedAction = new(new LinkedAction(compileAction, null), null);

		Assert.AreSame(compileAction, UBAExecutor.GetInnermostAction(mergedAction));
	}

	/// <summary>
	/// Checks that a compile action that no linked action wraps is given back unchanged
	/// </summary>
	[TestMethod]
	public void InnermostActionOfUnwrappedActionIsItself()
	{
		Action compileAction = new(ActionType.Compile);

		Assert.AreSame(compileAction, UBAExecutor.GetInnermostAction(compileAction));
	}
}
