// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using Microsoft.Extensions.Logging;

namespace UnrealBuildTool
{
	internal abstract partial class ClangToolChain : ISPCToolChain
	{
		protected virtual void GetLinkArguments_Optimizations(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			bool ltoEnabled = Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization);
			bool thinLTOEnabled = Options.HasFlag(ClangToolChainOptions.EnableThinLTO);
			bool spgoEnabled = Options.HasFlag(ClangToolChainOptions.SampleBasedPGO);

			if (linkEnvironment.PGOOptimize)
			{
				if (spgoEnabled)
				{
					arguments.Add($"-fprofile-sample-use=\"{NormalizeCommandLinePath(linkEnvironment.PGOProfileFile, linkEnvironment.RootPaths)}\"");
				}
				else
				{
					arguments.Add($"-fprofile-use=\"{NormalizeCommandLinePath(linkEnvironment.PGOProfileFile, linkEnvironment.RootPaths)}\"");
				}

				//
				// Clang emits a warning for each compiled function that doesn't have a matching entry in the profile data.
				// This can happen when the profile data is older than the binaries we're compiling.
				//
				// Disable this warning. It's far too verbose.
				//
				arguments.Add("-Wno-profile-instr-out-of-date");
				arguments.Add("-Wno-profile-instr-unprofiled");
				arguments.Add("-Wno-backend-plugin");
			}
			else if (linkEnvironment.PGOProfile)
			{
				arguments.Add("-fprofile-generate");

				// generate minimal debugging information for profiling
				arguments.Add("-gline-tables-only");
			}

			// Link Time Optimization (LTO)
			if (ltoEnabled)
			{
				if (thinLTOEnabled)
				{
					arguments.Add("-flto=thin");

					// lld should consider logical cores when determining how many threads to use
					arguments.Add("-Wl,--thinlto-jobs=all");

					DirectoryReference? thinLTOCacheDir = DirectoryReference.FromString(linkEnvironment.ThinLTOCacheDirectory);
					if (thinLTOCacheDir != null)
					{
						arguments.Add($"-Wl,--thinlto-cache-dir=\"{NormalizeCommandLinePath(thinLTOCacheDir, linkEnvironment.RootPaths)}\"");
						string? thinLTOCachePruningArgs = linkEnvironment.ThinLTOCachePruningArguments;
						if (thinLTOCachePruningArgs != null)
						{
							arguments.Add($"-Wl,--thinlto-cache-policy,{thinLTOCachePruningArgs}");
						}
					}

					if (Options.HasFlag(ClangToolChainOptions.ThinLTODistributed))
					{
						if (SupportsThinLTODistributor)
						{
							AddThinLTODistributorArguments(arguments, Info.Clang, linkEnvironment.RootPaths, lldLink: false);
						}
						else
						{
							Logger.LogWarning("Distributed ThinLTO requested but Clang {Version} does not support it; linking ThinLTO in-process", Info.ClangVersion);
						}
					}
				}
				else
				{
					arguments.Add("-flto");
				}

				AddDisableAutoUpgradeDebugInfoFlags(arguments);
			}

			if (Options.HasFlag(ClangToolChainOptions.EnableDeadStripping))
			{
				arguments.Add("-Wl,--gc-sections");
			}

			if (TargetRules?.bIdenticalCodeFolding == true)
			{
				arguments.Add("-Wl,--icf=all");
			}
		}

		protected virtual void GetLinkArguments_Sanitizers(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			// ASan
			if (Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer))
			{
				arguments.Add("-fsanitize=address");
				arguments.Add("-fsanitize-recover=address");
			}

			// TSan
			if (Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer))
			{
				arguments.Add("-fsanitize=thread");
			}

			// UBSan
			if (Options.HasFlag(ClangToolChainOptions.EnableUndefinedBehaviorSanitizer))
			{
				arguments.Add("-fsanitize=undefined");
			}

			// MSan
			if (Options.HasFlag(ClangToolChainOptions.EnableMemorySanitizer))
			{
				arguments.Add("-fsanitize=memory");
			}

			// LibFuzzer
			if (Options.HasFlag(ClangToolChainOptions.EnableLibFuzzer))
			{
				arguments.Add("-fsanitize=fuzzer");
			}
		}

		/// <summary>
		/// Link arguments for debug settings
		/// </summary>
		/// <param name="linkEnvironment">The link environment</param>
		/// <param name="arguments">Arguments to append to</param>
		protected virtual void GetLinkArguments_Debugging(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			arguments.Add("-Wl,--build-id=sha1");

			if (linkEnvironment.CreateDebugInfo && Options.HasFlag(ClangToolChainOptions.CompressDebugFile))
			{
				arguments.Add("-gz=zlib");
			}
		}

		protected virtual void GetLinkArguments_WarningsAndErrors(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			// always use absolute paths for errors, this can help IDEs go to the error properly
			arguments.Add("-fdiagnostics-absolute-paths");  // https://clang.llvm.org/docs/ClangCommandLineReference.html#cmdoption-clang-fdiagnostics-absolute-paths

			// https://clang.llvm.org/docs/ClangCommandLineReference.html#cmdoption-cla-fcolor-diagnostics
			if (Log.ColorConsoleOutput)
			{
				arguments.Add("-fdiagnostics-color");
			}

			// https://clang.llvm.org/docs/ClangCommandLineReference.html#cmdoption-clang-fdiagnostics-format
			if (OperatingSystem.IsWindows())
			{
				arguments.Add("-fdiagnostics-format=msvc");
			}

			DirectoryReference? crashDiagnosticDirectory = DirectoryReference.FromString(linkEnvironment.CrashDiagnosticDirectory);
			if (crashDiagnosticDirectory != null)
			{
				if (DirectoryReference.Exists(crashDiagnosticDirectory))
				{
					arguments.Add($"-fcrash-diagnostics-dir=\"{NormalizeCommandLinePath(crashDiagnosticDirectory, linkEnvironment.RootPaths)}\"");
				}
				else
				{
					Log.TraceWarningOnce("CrashDiagnosticDirectory has been specified but directory \"{CrashDiagnosticDirectory}\" does not exist. Linker argument \"-fcrash-diagnostics-dir\" has been discarded.", crashDiagnosticDirectory);
				}
			}
		}

		/// <summary>
		/// Link arguments that make the linker report its timing
		/// </summary>
		/// <param name="linkEnvironment">The link environment</param>
		/// <param name="arguments">Arguments to append to</param>
		protected virtual void GetLinkArguments_Timing(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			if (linkEnvironment.PrintTimingInfo)
			{
				// lld writes the time trace next to the output file
				arguments.Add("-Wl,--time-trace");
			}
		}

		protected virtual void GetArchiveArguments_Global(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			GetLinkArguments_WarningsAndErrors(linkEnvironment, arguments);
		}

		protected virtual void GetLinkArguments_Global(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			if (linkEnvironment.AlignSegmentsForHugePages)
			{
				arguments.Add("-Wl,-z,max-page-size=0x200000");
			}

			GetLinkArguments_Optimizations(linkEnvironment, arguments);

			GetLinkArguments_Sanitizers(linkEnvironment, arguments);

			GetLinkArguments_Debugging(linkEnvironment, arguments);

			GetLinkArguments_WarningsAndErrors(linkEnvironment, arguments);

			GetLinkArguments_Timing(linkEnvironment, arguments);
		}

		protected virtual void AddDisableAutoUpgradeDebugInfoFlags(List<string> arguments)
		{
			// we build everything with the same toolchain, so we don't want to upgrade debug info because it runs validation and is expensive
			arguments.Add("-Wl,-mllvm,-disable-auto-upgrade-debug-info");
		}
	}
}
