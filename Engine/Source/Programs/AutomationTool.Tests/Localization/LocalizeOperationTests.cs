// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using EpicGames.Localization;
using Microsoft.Extensions.Logging.Abstractions;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace AutomationTool.Tests.Localization;

[TestClass]
public class LocalizeOperationTests
{
	[TestMethod]
	public void NoRequestedStepsRunsEveryStepButGenerateReports()
	{
		List<string> stepNames = LocalizeOperation.ResolveLocalizationStepNames(null);
		Assert.IsTrue(stepNames.SequenceEqual(["Download", "Gather", "Import", "Export", "Compile", "Upload", "Monolithic"]));
	}

	[TestMethod]
	public void RequestedStepsTakeTheirDocumentedSpelling()
	{
		List<string> stepNames = LocalizeOperation.ResolveLocalizationStepNames([" import", "EXPORT ", "generatereports"]);
		Assert.IsTrue(stepNames.SequenceEqual(["Import", "Export", "GenerateReports", "Monolithic"]));
	}

	[TestMethod]
	public void GatherDropsGenerateReports()
	{
		List<string> stepNames = LocalizeOperation.ResolveLocalizationStepNames(["GenerateReports", "Gather"]);
		Assert.IsTrue(stepNames.SequenceEqual(["Gather", "Monolithic"]));
	}

	[TestMethod]
	public void UnknownStepsAreKeptTrimmed()
	{
		List<string> stepNames = LocalizeOperation.ResolveLocalizationStepNames([" Custom "]);
		Assert.IsTrue(stepNames.SequenceEqual(["Custom", "Monolithic"]));
	}

	[TestMethod]
	public void MissingTemplateConfigFileStopsTheRun()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			LocalizeOptions options = new()
			{
				UEProjectRoot = root,
				UEProjectDirectory = "Engine",
				LocalizationProjectNames = ["Engine"],
				TemplateLocalizationConfigFiles = ["Config/Localization/Missing.ini"],
			};
			Assert.IsFalse(LocalizeOperation.Execute(options, NullLogger.Instance));
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	[TestMethod]
	public void NothingToGatherDoesNothing()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			// No localization targets and no platforms or plugins to gather, so there are no batches
			LocalizeOptions options = new()
			{
				UEProjectRoot = root,
				UEProjectDirectory = "Engine",
				IncludePlatforms = true,
				DryRun = true,
			};
			Assert.IsTrue(LocalizeOperation.Execute(options, NullLogger.Instance));
			Assert.IsFalse(DirectoryReference.Exists(DirectoryReference.Combine(root, "Engine", "Saved")));
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	[TestMethod]
	public void ProviderWithoutCommandTakesItsSettingsFromItsArguments()
	{
		LocalizationProvider.LocalizationProviderArgs args = new()
		{
			LocalizationBranch = "Release-1.0",
			bUploadAllCultures = true,
			bIsRunningDryRun = true,
		};
		TestLocalizationProvider provider = new(args);
		Assert.AreEqual("Release-1.0", provider.BranchName);
		Assert.IsTrue(provider.UploadAllCultures);
		Assert.IsTrue(provider.DryRun);
	}

	[TestMethod]
	public void ProviderWithCommandIsADryRunWhenItsArgumentsSaySo()
	{
		LocalizationProvider.LocalizationProviderArgs args = new()
		{
			Command = new TestCommand(),
			bIsRunningDryRun = true,
		};
		TestLocalizationProvider provider = new(args);
		Assert.IsTrue(provider.DryRun);
	}

	[TestMethod]
	public void ProviderCommandDryRunWithoutDryRunOptionIsRefused()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			LocalizeOptions options = new()
			{
				UEProjectRoot = root,
				UEProjectDirectory = "Engine",
				ProviderCommand = new TestCommand { Params = ["DryRun"] },
			};
			Assert.ThrowsExactly<AutomationException>(() => LocalizeOperation.Execute(options, NullLogger.Instance));
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	private static DirectoryReference CreateTempDirectory()
	{
		DirectoryReference directory = new(Path.Join(Path.GetTempPath(), $"LocalizeOperationTests-{Guid.NewGuid():N}"));
		DirectoryReference.CreateDirectory(directory);
		return directory;
	}

	private sealed class TestCommand : BuildCommand
	{
		public override void ExecuteBuild()
		{
		}
	}

	private sealed class TestLocalizationProvider(LocalizationProvider.LocalizationProviderArgs args) : LocalizationProvider(args)
	{
		public string BranchName => LocalizationBranchName;
		public bool UploadAllCultures => bUploadAllCultures;
		public bool DryRun => bIsRunningDryRun;
	}
}
