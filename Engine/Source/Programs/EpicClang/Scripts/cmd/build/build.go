// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Build script for rebuilding the EpicClang compiler toolchain and opening
// the rebuilt files for edit in p4.
//
// Prerequisites:
//   - Go compiler. Download from https://go.dev/doc/install
//
// Usage: run the build.bat (Windows) or build.sh (macOS) wrapper from any
// directory. Pass "--help" to see the available actions and flags.
//
// # LLVM Source Patching
//
// The EpicClang compiler is built from a specific upstream LLVM tag (e.g.
// llvmorg-23.1.5) with a series of patches applied on top. Each patch
// represents one logical change (CL) and is stored as a git format-patch file
// in the P4 patch directory (Patches/LLVM23).
//
// The build script maintains a local git checkout of the LLVM source at:
//
//	Engine/Intermediate/EpicClang/llvm-<N>/source/
//
// Patches are applied as git commits on top of the upstream tag. The script
// bidirectionally syncs between these source commits and the P4 patch files:
//
//   - If you commit changes to the local LLVM source, the script exports
//     them to the P4 patch directory via "git format-patch".
//   - If someone updates the P4 patch files, the script resets the source
//     to the tag and re-applies all patches via "git apply".
//   - Conflicts are detected per-patch using a cached hash of each patch's
//     content (stored in source-patch-cache.json in the intermediate dir).
//
// To add a new patch:
//
//  1. Make your changes in the local LLVM source checkout.
//  2. Commit them with a descriptive message (this becomes the patch subject).
//  3. Run build.bat (or ./build.sh). The script exports your new commit as a
//     patch file to the P4 directory and reconciles it.
//
// To modify an existing patch:
//
//  1. Use "git rebase -i <tag>" in the local LLVM source to edit the commit.
//  2. Run build.bat (or ./build.sh). The script detects the change and updates
//     the corresponding P4 patch file.
package main

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"maps"
	"math"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"reflect"
	"regexp"
	"runtime"
	"slices"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"epicgames.com/epicclang/Scripts/utils/fs"
	"epicgames.com/epicclang/Scripts/utils/platform"
	"epicgames.com/epicclang/Scripts/utils/term"
	"epicgames.com/epicclang/Scripts/utils/uepaths"
)

const (
	// the url of the remote LLVM repo
	llvmGitRepo = "https://github.com/llvm/llvm-project.git"

	// the url & tag of rpmalloc
	rpmallocGitRepo = "https://github.com/mjansson/rpmalloc.git"
	rpmallocGitTag  = "1.4.5"

	// substDrive is the virtual drive letter we map onto each LLVM version's
	// intermediate directory via the Windows "subst" command. Mapping a fixed
	// drive letter onto a per-checkout physical path ensures ninja invokes clang
	// with the same source path on every build, regardless of which physical
	// drive the checkout lives on. clang's MSVC anonymous-namespace mangler
	// hashes the main file's path verbatim and has no prefix-map equivalent, so
	// without this two checkouts would otherwise produce byte-different binaries.
	// The value is shared with the symbolize tool via uepaths.SubstDrive, which
	// rewrites this prefix back to the project root when reporting source paths.
	substDrive = uepaths.SubstDrive

	// buildPIDFileName is written under paths.Intermediate immediately after
	// substDrive is mapped, and removed on teardown. If a later run finds
	// substDrive already mapped, this file lets us decide whether the prior
	// owner is still alive (wait) or gone (recover the mapping ourselves).
	buildPIDFileName = "build.pid"

	// waitPollInterval is how often we re-check the subst mapping and the
	// owning process while waiting for a concurrent build to finish.
	waitPollInterval = 2 * time.Second
)

// Compiler-rt target triples. Each is used verbatim as the build/install flavor
// and as -DEPIC_CLANG_ARCH, and is mapped to a deploy (os, arch) by
// compilerRTTargets.
const (
	tripleWinX64     = "x86_64-pc-windows-msvc"
	tripleWinArm64   = "aarch64-pc-windows-msvc"
	tripleLinuxX64   = "x86_64-unknown-linux-gnu"
	tripleLinuxArm64 = "aarch64-unknown-linux-gnueabi"
	tripleMacArm64   = "arm64-apple-darwin"
)

// macDeploymentTarget is the oldest macOS release the Mac host toolchain runs
// on. It matches MinSoftwareVersion in Engine/Config/Mac/Mac_SDK.json, the
// oldest macOS that the editor supports.
const macDeploymentTarget = "15.0"

var (
	// Paths for the build directory.
	// Variables "${Blah}" will be expanded to other paths in the same structure.
	unexpandedRootPaths = RootPaths{
		Intermediate:      "${ProjectRoot}/Engine/Intermediate/EpicClang",
		EpicClang:         "${ProjectRoot}/Engine/Source/Programs/EpicClang",
		PatchDir:          "${EpicClang}/Patches",
		ProfDataDir:       "${EpicClang}/ProfData",
		CMakeFiles:        "${EpicClang}/CMake",
		Lit:               "${EpicClang}/Lit",
		ZLib:              "${ProjectRoot}/Engine/Source/ThirdParty/zlib/1.3",
		LLVMCleanRepo:     "${Intermediate}/llvm-repo",
		RpmallocSource:    "${Intermediate}/rpmalloc",
		Bootstrap:         "${UESdksRoot}/HostWin64/Win64/LLVM/18.1.8",
		CarefullyRedist:   "${UESdksRoot}/HostWin64",
		SysrootsRoot:      "${UESdksRoot}/Sysroots/Linux",
		VSInclude:         "${CarefullyRedist}/Win64/VS2022/14.38.33130/INCLUDE",
		WindowsKitInclude: "${CarefullyRedist}/Win64/Windows Kits/10.0.22621.0/include/10.0.22621.0",
		// Per-architecture import libraries, passed as explicit /libpath: flags so
		// the link does not depend on an ambient LIB env var. x64 is always
		// required; arm64 is only needed when cross-building the arm64 host.
		VSLibX64:               "${CarefullyRedist}/Win64/VS2022/14.38.33130/lib/x64",
		WindowsKitLibUcrtX64:   "${CarefullyRedist}/Win64/Windows Kits/10.0.22621.0/lib/10.0.22621.0/ucrt/x64",
		WindowsKitLibUmX64:     "${CarefullyRedist}/Win64/Windows Kits/10.0.22621.0/lib/10.0.22621.0/um/x64",
		VSLibArm64:             "${CarefullyRedist}/Win64/VS2022/14.38.33130/lib/arm64",
		WindowsKitLibUcrtArm64: "${CarefullyRedist}/Win64/Windows Kits/10.0.22621.0/lib/10.0.22621.0/ucrt/arm64",
		WindowsKitLibUmArm64:   "${CarefullyRedist}/Win64/Windows Kits/10.0.22621.0/lib/10.0.22621.0/um/arm64",
		CMakeBin:               "${ProjectRoot}/Engine/Extras/ThirdPartyNotUE/CMake/bin",
		NinjaBin:               "${ProjectRoot}/Engine/Extras/ThirdPartyNotUE/ninja-build",
		UbaBin:                 "${ProjectRoot}/Engine/Binaries/Win64/UnrealBuildAccelerator/x64",
		NSISBin:                "C:/Program Files (x86)/NSIS/Bin",
		PythonBin:              "", // set from PythonVersions.txt by enginePythonBin
		// LinuxDeployDir, MacDeployDir and WindowsDeployDir are filled in from
		// uepaths once the project root is known; see run.
	}

	allLLVMVersions = []LLVMVersion{
		{
			major:      23,
			minor:      1,
			patch:      8,
			revision:   "v27",
			sysrootTag: "rockylinux8",

			patchDir:         "LLVM23",
			profdata:         "llvm23-instrumented.profdata",
			deployToP4:       true,
			bootstrapVersion: "21.1.8",
		},
	}

	// The compiler-rt runtimes a Windows x64 machine builds. These are target
	// artifacts (the code runs on the target, not the host), so each is built
	// once by the bootstrap regardless of which host toolchains are produced.
	// Each runtime deploys under its host OS root's lib/<arch>. A Mac replaces
	// this list in configureForBuildMachine.
	compilerRTTargets = []compilerRTTarget{
		{tripleWinX64, platform.Windows, platform.X64},
		{tripleWinArm64, platform.Windows, platform.Arm64},
		{tripleLinuxX64, platform.Linux, platform.X64},
		{tripleLinuxArm64, platform.Linux, platform.Arm64},
	}

	// The LLVM utility programs that deploy, under their upstream names, into
	// every host's bin directory. The compiler driver and the language server are
	// absent from this list because they deploy under Epic-specific names, so
	// copyHostBinaries handles those two separately. clang-tidy is also absent,
	// because it comes from clang-tools-extra, which a PGO-instrumented build
	// omits. copyHostBinaries deploys it alongside the language server.
	llvmToolsToDeploy = []string{
		"clang-format",
		"ld.lld",
		"lld-link",
		"llvm-ar",
		"llvm-cov",
		"llvm-cxxfilt",
		"llvm-dwp",
		"llvm-objcopy",
		"llvm-objdump",
		"llvm-pdbutil",
		"llvm-profdata",
		"llvm-readelf",
		"llvm-readobj",
		"llvm-strip",
		"llvm-symbolizer",
		"llvm-undname",
		"llvm-dwarfdump",
	}

	// The libc++ runtimes a Windows x64 machine builds. Like compiler-rt these
	// are target artifacts, built once by the bootstrap and deployed under
	// their host OS root's lib/<arch>. Only Linux targets need one, because
	// Windows targets use the MSVC STL. A Mac builds none.
	libCxxTargets = []compilerRTTarget{
		{tripleLinuxX64, platform.Linux, platform.X64},
		{tripleLinuxArm64, platform.Linux, platform.Arm64},
	}

	// The host toolchains a Windows x64 machine builds and deploys. A host is
	// the platform the compiler binaries run on. windowsX64 must come first,
	// because it is built natively and provides the native LLVM build tools
	// (tblgen, etc.) and the PGO profile that the cross-built hosts reuse. A
	// Mac replaces this list in configureForBuildMachine.
	hostsToBuild = []HostType{windowsX64, windowsArm64, linuxX64, linuxArm64}

	// nativeHost is the host toolchain built for the machine this script runs
	// on, and the only one whose build tools can run here. The lit tests run
	// only when it is windowsX64.
	nativeHost = windowsX64
)

// configureForBuildMachine selects the hosts and targets this machine builds.
//
// A Windows x64 machine builds the Windows and Linux hosts and their runtimes,
// cross-compiling all but its own. An arm64 Mac builds the macOS hosts and the
// Darwin runtimes, because they need Xcode's tools and SDK. It builds the arm64
// host natively and cross-compiles the x64 host. The two sets deploy to
// separate roots, so each machine's deploy leaves the other's binaries alone,
// and the EpicClang BuildGraph joins them into one changelist.
func configureForBuildMachine() error {
	switch {
	case runtime.GOOS == "windows" && runtime.GOARCH == "amd64":
		return nil
	case runtime.GOOS == "darwin" && runtime.GOARCH == "arm64":
		nativeHost = macArm64
		// macArm64 comes first, because the x64 host uses its LLVM build
		// tools.
		hostsToBuild = []HostType{macArm64, macX64}
		// One Darwin runtimes build serves both macOS hosts, because every
		// Darwin runtime is a single library that holds an arm64 and an x86_64
		// slice.
		compilerRTTargets = []compilerRTTarget{{tripleMacArm64, platform.Mac, platform.Arm64}}
		// Darwin targets use the libc++ that ships in the macOS SDK.
		libCxxTargets = nil
		return nil
	default:
		return fmt.Errorf("EpicClang builds on a Windows x64 machine or an arm64 Mac, not on %v/%v", runtime.GOOS, runtime.GOARCH)
	}
}

// hostOSes returns the operating systems of hostsToBuild, each once, in the
// order they first appear.
func hostOSes() []platform.OS {
	oses := []platform.OS{}
	for _, host := range hostsToBuild {
		if !slices.Contains(oses, host.os) {
			oses = append(oses, host.os)
		}
	}
	return oses
}

// deployRootFor returns the P4 binaries root for a host operating system.
func deployRootFor(hostOS platform.OS, paths RootPaths) string {
	return HostType{os: hostOS}.deployRoot(paths)
}

// HostType identifies the platform that a built compiler toolchain runs on. The
// arch value is used verbatim as the deployed host-architecture directory name
// (e.g. .../23/bin/arm64), which is why the platform tokens are lowercase: they
// match their sibling directories (include, lib, windows, linux) and the paths
// UnrealBuildTool looks under.
type HostType struct {
	os   platform.OS
	arch platform.Arch
}

var (
	windowsX64   = HostType{os: platform.Windows, arch: platform.X64}
	windowsArm64 = HostType{os: platform.Windows, arch: platform.Arm64}
	linuxX64     = HostType{os: platform.Linux, arch: platform.X64}
	linuxArm64   = HostType{os: platform.Linux, arch: platform.Arm64}
	macArm64     = HostType{os: platform.Mac, arch: platform.Arm64}
	macX64       = HostType{os: platform.Mac, arch: platform.X64}
)

// String returns the "<os>-<arch>" form used as the intermediate flavor and in
// log messages, e.g. "windows-arm64".
func (h HostType) String() string { return string(h.os) + "-" + string(h.arch) }

// deployRoot returns the P4 binaries root for the host operating system.
func (h HostType) deployRoot(paths RootPaths) string {
	switch h.os {
	case platform.Windows:
		return paths.WindowsDeployDir
	case platform.Linux:
		return paths.LinuxDeployDir
	case platform.Mac:
		return paths.MacDeployDir
	default:
		panic(fmt.Sprintf("no deploy root for host operating system %q", h.os))
	}
}

// sysrootDirName returns the per-host directory name used inside the sysroot
// store. These names are chosen by the sysroot producer
// (Engine/Build/BatchFiles/Linux/Toolchain/build_linux_toolchain.sh) and match
// the //Depot/CarefullyRedist host split.
//
// This collapses windowsX64/windowsArm64 onto one name and linuxX64/linuxArm64
// onto another. That is correct for now: the sysroot is only produced for x64
// hosts, and assembleBundle rejects arm64 hosts outright.
func (h HostType) sysrootDirName() string {
	if h.os == platform.Linux {
		return "HostLinux"
	}
	return "HostWin64"
}

// exeExt returns the executable suffix for binaries that run on this host.
// Unix.cmake computes the same value as TOOL_EXT from WIN32.
func (h HostType) exeExt() string {
	if h.os == platform.Windows {
		return ".exe"
	}
	return ""
}

// compilerRTTarget describes one compiler-rt runtime build. triple is the target
// triple (also the build/install flavor and EPIC_CLANG_ARCH); os is the target
// operating system, which selects the deploy root, and arch (platform.X64 or
// platform.Arm64) the lib/<arch> directory it deploys into.
type compilerRTTarget struct {
	triple string
	os     platform.OS
	arch   platform.Arch
}

var errErrorAlreadyPrinted = fmt.Errorf("an error occurred (see previous messages)")

type RootPaths struct {
	ProjectRoot    string
	Intermediate   string
	EpicClang      string
	PatchDir       string
	ProfDataDir    string
	CMakeFiles     string
	Lit            string
	LLVMCleanRepo  string
	RpmallocSource string
	ZLib           string
	UESdksRoot     string

	// Bootstrap is the default host compiler, LLVM 18.1.8. The runtimes set the
	// floor, not LLVM: libc++ warns on compilers older than roughly its own
	// version minus two (libcxx/include/__configuration/compiler.h), and
	// the warnings-as-errors build turns that warning into a failure.
	// LLVMVersion.bootstrapVersion overrides it when that version's libc++
	// needs a newer compiler.
	//
	// Raise the bootstrap only when the libc++ floor moves. A newer host
	// compiler reports warnings that LLVM_ENABLE_WERROR turns into failures
	// in the out-of-tree sources, and invalidates the PGO profile in ProfData
	// until genpgo regenerates it.
	Bootstrap       string
	CarefullyRedist string

	// SysrootsRoot is the root of the sysroot store, one directory per
	// generation, named by distro tag. Each generation holds one archive per
	// host:
	//
	//   <root>/rockylinux8/sysroot-rockylinux8-Host{Linux,Win64}.zip
	//
	// They stay archives because the sysroot holds headers whose names differ
	// only in case, and both an unpacked tree on Windows and a checkin to a
	// case-insensitive server keep only one of each pair. There are two
	// consumers:
	//
	//   - Bundling reads each host's archive (see sysrootArchive).
	//   - The compiler build needs an unpacked tree, because clang wants
	//     --sysroot, so it extracts the HostWin64 archive into the intermediate
	//     directory (see ensureSysrootExtracted) and passes that tree as
	//     CAREFULLY_REDIST_DIR (see sysrootDir).
	//
	// The host split exists because the sysroot carries host-specific GNU cross
	// tools in bin/ (Unix.cmake resolves <triple>-ranlib and friends from
	// there, with a .exe suffix on Windows).
	//
	// Sysroots come from Engine/Build/BatchFiles/Linux/Toolchain/RunMe.sh and
	// live outside any UE stream so one copy serves many. Override with
	// UE_SYSROOTS_ROOT. They are not under CarefullyRedist's Host<X> trees,
	// which are sorted by consuming host: here "Host" names the toolchain being
	// produced, so assembling the Linux bundle on Windows reads the HostLinux
	// archive and no single Host<X> tree fits.
	SysrootsRoot string

	VSInclude              string
	WindowsKitInclude      string
	VSLibX64               string
	WindowsKitLibUcrtX64   string
	WindowsKitLibUmX64     string
	VSLibArm64             string
	WindowsKitLibUcrtArm64 string
	WindowsKitLibUmArm64   string
	CMakeBin               string
	NinjaBin               string
	UbaBin                 string
	PythonBin              string
	LinuxDeployDir         string

	// NSISBin holds makensis. NSIS is not part of the engine tree and is not
	// installed on every build machine, so the bundle step skips installer
	// creation when it is absent. Override with NSIS_BIN.
	NSISBin string

	WindowsDeployDir string
	MacDeployDir     string
}

type LLVMVersion struct {
	major int
	minor int
	patch int

	// revision is the Epic toolchain revision, e.g. "v27". Together with the
	// LLVM semantic version and sysrootTag it forms the toolchain version
	// identifier (see toolchainVersion), which is the single string naming a
	// toolchain release and selects both the LLVM to fetch and the sysroot to
	// build against.
	revision string

	// sysrootTag names the sysroot generation this toolchain builds against,
	// e.g. "rockylinux8". It is the trailing component of the toolchain version
	// identifier and selects a directory under SysrootsRoot. Sysroots change
	// only when the minspec OS changes, so this moves far less often than the
	// LLVM version.
	sysrootTag string

	patchDir   string
	profdata   string
	deployToP4 bool

	// bootstrapVersion overrides the default SDK compiler for this version.
	bootstrapVersion string
}

// toolchainVersion returns the toolchain version identifier, e.g.
// "v27_clang-23.1.5-rockylinux8". This is the name a released toolchain is
// published under, and the single identifier from which the LLVM version and
// the sysroot generation are both derived.
func (v LLVMVersion) toolchainVersion() string {
	return fmt.Sprintf("%s_clang-%s-%s", v.revision, v.semver(), v.sysrootTag)
}

// patchFile holds the filename and content of a single patch.
type patchFile struct {
	name    string
	content string
}

// stdoutIsTerminal is true if stdout is connected to a terminal (not a pipe or
// file). It aliases term.StdoutIsTerminal so existing call sites are unchanged.
var stdoutIsTerminal = term.StdoutIsTerminal

func main() {
	term.EnableColors()
	if err := run(); err != nil {
		if err != errErrorAlreadyPrinted {
			fmt.Fprintln(os.Stderr, ansiEscRed, err, ansiEscNormal)
		}
		os.Exit(1)
	}
}

func run() error {
	flag.Usage = func() {
		allActionNames, defaultActionNames := []string{}, []string{}
		r := reflect.ValueOf(defaultActions)
		for i, n := 0, r.Type().NumField(); i < n; i++ {
			name := strings.ToLower(r.Type().Field(i).Name)
			allActionNames = append(allActionNames, name)
			if r.Field(i).Bool() {
				defaultActionNames = append(defaultActionNames, name)
			}
		}

		fmt.Fprintf(flag.CommandLine.Output(), `EpicClang toolchain build script

usage:

  build.bat [flags] [actions] [tests]    (or ./build.sh)

actions:

  any combination of: %v
  default:            %v

tests:

  Arguments that follow the test action, up to the next action, name the
  tests to run in place of the whole suite. Each is a file glob matching a
  test file or directory, relative to the Lit directory.

    build.bat test AutoRTFM/Linkage/ICFFoldSafety.cpp
    build.bat test AutoRTFM/Linkage
    build.bat test AutoRTFM/*/ICFFoldSafety.cpp

flags:

`, strings.Join(allActionNames, " "), strings.Join(defaultActionNames, " "))
		flag.PrintDefaults()
	}
	isVerbose := flag.Bool("verbose", false, "print verbose messages")
	buildType := flag.String("build", "RELEASE", "the cmake build type to use (e.g. RELEASE, DEBUG, etc)")
	llvmVersionsToBuildStr := flag.String("version", "all", "a comma separated list of LLVM versions to build/test/deploy. Possible versions: "+fmt.Sprint(allLLVMVersions))
	forceDeploy := flag.Bool("force-deploy", false, "deploy even if the build type is not RELEASE")
	skipP4Reconcile := flag.Bool("skip-p4-reconcile", false, "skip the p4 reconcile and file-type steps in deploy; use when a later step (e.g. the BuildGraph <Reconcile> task) owns p4 submission")
	useUBA := flag.Bool("uba", false, "distribute the ninja build/install step via UbaNinja.exe")
	flag.Parse()

	// Parse llvmVersionsToBuildStr.
	llvmVersionsToBuild := []LLVMVersion{}
	if *llvmVersionsToBuildStr == "all" {
		llvmVersionsToBuild = allLLVMVersions
	} else {
		versionsByName := map[string]LLVMVersion{}
		for _, v := range allLLVMVersions {
			n := fmt.Sprint(v.major)
			// add aliases to avoid being picky
			versionsByName[n] = v
			versionsByName["llvm"+n] = v
			versionsByName["llvm-"+n] = v
		}
		for _, tok := range strings.Split(*llvmVersionsToBuildStr, ",") {
			name := strings.TrimSpace(tok)
			if v, ok := versionsByName[name]; ok {
				llvmVersionsToBuild = append(llvmVersionsToBuild, v)
			} else {
				return fmt.Errorf("unknown llvm version '%v'. Possible versions: %v", name, allLLVMVersions)
			}
		}
		if len(llvmVersionsToBuild) == 0 {
			return fmt.Errorf("no llvm versions have been specified, nothing to do")
		}
	}

	// Parse the positional arguments. Each one is either an action name or, when
	// it follows the test action, a glob naming the tests to run. The globs can
	// only be expanded once the project root is known, so they are gathered as
	// written here and resolveTestPatterns reports any that matches nothing.
	actions := defaultActions
	testPatterns := []string{}
	if args := flag.Args(); len(args) > 0 {
		actionToField := map[string]reflect.Value{}
		{
			v := reflect.ValueOf(&actions).Elem()
			t := v.Type()
			for i, n := 0, t.NumField(); i < n; i++ {
				name := strings.ToLower(t.Field(i).Name)
				actionToField[name] = v.Field(i)
			}
		}

		actions = Actions{}
		takingTests := false
		for _, arg := range args {
			if field, ok := actionToField[arg]; ok {
				field.SetBool(true)
				// The test action is the only one that takes arguments of its own,
				// and they run out at the next action.
				takingTests = field.Addr().Pointer() == reflect.ValueOf(&actions.Test).Pointer()
				continue
			}
			if !takingTests {
				return fmt.Errorf("unknown action: '%v'", arg)
			}
			testPatterns = append(testPatterns, arg)
		}
	}

	// Deploy wipes the deploy directories and recopies every deployed version,
	// so each of them has to be selected.
	if actions.Deploy {
		for _, deployed := range allLLVMVersions {
			if deployed.deployToP4 && !slices.Contains(llvmVersionsToBuild, deployed) {
				return fmt.Errorf("deploy requires every deployed LLVM version, but %v is not in --version %v", deployed, *llvmVersionsToBuildStr)
			}
		}
	}

	if err := configureForBuildMachine(); err != nil {
		return err
	}

	// Find the project root.
	projectRoot, err := uepaths.ProjectRoot()
	if err != nil {
		return err
	}

	// Find the UE SDK root directory from the environment variables. A Mac
	// builds with Xcode and needs nothing from it.
	ueSdksRoot, ok := os.LookupEnv("UE_SDKS_ROOT")
	if !ok && nativeHost.os == platform.Windows {
		return fmt.Errorf("environment variable 'UE_SDKS_ROOT' not set")
	}

	// Expand root paths into absolute paths.
	rootPaths := unexpandedRootPaths
	rootPaths.ProjectRoot = projectRoot
	rootPaths.UESdksRoot = filepath.ToSlash(ueSdksRoot)
	if err := expandAllFields(&rootPaths); err != nil {
		return fmt.Errorf("failed to expand root paths: %v", err)
	}

	// The engine's Python, at the version PythonVersions.txt selects for this
	// machine's platform.
	pythonPlatform := "Win64"
	if nativeHost.os == platform.Mac {
		pythonPlatform = "Mac"
	}
	pythonBin, err := enginePythonBin(projectRoot, pythonPlatform)
	if err != nil {
		return err
	}
	rootPaths.PythonBin = pythonBin

	// The deploy roots come from uepaths so that this script and the tools that
	// read the deployed toolchain back share one definition of the layout.
	rootPaths.WindowsDeployDir = uepaths.DeployRoot(projectRoot, platform.Windows)
	rootPaths.LinuxDeployDir = uepaths.DeployRoot(projectRoot, platform.Linux)
	rootPaths.MacDeployDir = uepaths.DeployRoot(projectRoot, platform.Mac)
	// The sysroot store lives outside any UE stream, so one copy can serve
	// builds of many streams. Its location is therefore configuration rather
	// than a tree-relative path: UE_SYSROOTS_ROOT overrides the default. Empty
	// counts as unset, here and for NSIS_BIN below.
	if sysrootsRoot := os.Getenv("UE_SYSROOTS_ROOT"); sysrootsRoot != "" {
		rootPaths.SysrootsRoot = filepath.ToSlash(sysrootsRoot)
	}

	// NSIS lives outside the engine tree at a machine-specific location, so
	// allow its default install path to be overridden the same way.
	if nsisBin := os.Getenv("NSIS_BIN"); nsisBin != "" {
		rootPaths.NSISBin = filepath.ToSlash(nsisBin)
	}

	// Create any root directories that may be missing. Only the deploy roots of
	// the hosts this machine builds are created, so that a build never leaves
	// an empty deploy root for another machine's hosts in the workspace.
	rootsToCreate := []string{
		rootPaths.Intermediate,
		rootPaths.LLVMCleanRepo,
		rootPaths.RpmallocSource,
	}
	for _, hostOS := range hostOSes() {
		rootsToCreate = append(rootsToCreate, deployRootFor(hostOS, rootPaths))
	}
	for _, path := range rootsToCreate {
		if err := mkdir(path); err != nil {
			return err
		}
	}

	// Paths that are only needed for a specific mode or host toolchain and so must
	// not gate a build that does not use them. These are validated lazily by the
	// step that consumes them (see buildClang's Windows arm64 branch, and the -uba
	// UbaNinja.exe check below) rather than being required to exist for every
	// invocation.
	optionalPaths := map[string]bool{
		"VSLibArm64":             true,
		"WindowsKitLibUcrtArm64": true,
		"WindowsKitLibUmArm64":   true,
		"UbaBin":                 true,
		// Only Linux targets need a sysroot, and the store existing says
		// nothing about whether the specific generation a toolchain wants is
		// present. Validated per LLVM version in build() instead.
		"SysrootsRoot": true,
		// The effective bootstrap is validated for each selected LLVM version.
		"Bootstrap": true,
		// NSIS is an optional external dependency; absence only costs the
		// Windows installer, not the rest of the build.
		"NSISBin": true,
	}

	// The deploy roots of hosts that another machine builds may be absent.
	for name, hostOS := range map[string]platform.OS{
		"WindowsDeployDir": platform.Windows,
		"LinuxDeployDir":   platform.Linux,
		"MacDeployDir":     platform.Mac,
	} {
		if !slices.Contains(hostOSes(), hostOS) {
			optionalPaths[name] = true
		}
	}

	// A Mac builds with Xcode's compiler and SDK, so UE_SDKS_ROOT, the Windows
	// SDK, the bootstrap compiler and the Linux sysroots are not needed there.
	// Nor is the in-tree ninja, which is Windows only, so ninja comes from PATH
	// instead.
	if nativeHost.os == platform.Mac {
		for _, name := range []string{
			"UESdksRoot",
			"CarefullyRedist",
			"VSInclude",
			"WindowsKitInclude",
			"VSLibX64",
			"WindowsKitLibUcrtX64",
			"WindowsKitLibUmX64",
			"NinjaBin",
		} {
			optionalPaths[name] = true
		}
	}

	// Check all paths use forward slashes and that the required ones exist.
	for name, path := range structToMap(rootPaths) {
		if strings.ContainsRune(path, '\\') {
			return fmt.Errorf("'%v' contains backslashes: '%v'", name, path)
		}
		if !optionalPaths[name] && !isDir(path) {
			return fmt.Errorf("'%v' not found at '%v'", name, path)
		}
	}

	for _, llvmVersion := range llvmVersionsToBuild {
		bootstrap := llvmVersion.bootstrapDir(rootPaths)
		if nativeHost.os == platform.Windows && !isDir(bootstrap) {
			return fmt.Errorf("bootstrap prerequisite for LLVM %v not found at '%v'", llvmVersion.semver(), bootstrap)
		}
	}

	// Find all the executables used by this build script.
	tools, err := findTools(rootPaths)
	if err != nil {
		return err
	}

	// Validate UbaNinja.exe only when -uba is requested, so the binary being
	// absent never blocks a normal local build.
	if *useUBA && !isFile(tools.ubaNinja) {
		return fmt.Errorf("-uba requested but UbaNinja.exe not found at '%v'", tools.ubaNinja)
	}

	// Expand the test globs into the paths that lit will be given.
	testPaths, err := resolveTestPatterns(rootPaths.Lit, testPatterns)
	if err != nil {
		return err
	}

	// Construct the builder and build each LLVM version.
	b := Builder{
		isVerbose:       *isVerbose,
		actions:         actions,
		forceDeploy:     *forceDeploy,
		skipP4Reconcile: *skipP4Reconcile,
		useUBA:          *useUBA,
		tools:           tools,
		paths:           rootPaths,
		testPatterns:    testPatterns,
		testPaths:       testPaths,
		cmakeBuildType:  strings.ToLower(*buildType),
	}

	fmt.Printf("Running actions %v for %v\n", actions, llvmVersionsToBuild)

	if b.actions != (Actions{Deploy: true}) {
		for _, llvmVersion := range llvmVersionsToBuild {
			if err := b.do(llvmVersion.name(), func() error {
				return b.build(llvmVersion)
			}); err != nil {
				return err
			}
		}
	}

	if b.actions.Deploy {
		if b.forceDeploy || b.cmakeBuildType == "release" {
			b.do("deploying build", func() error {
				return b.deploy()
			})
		} else {
			b.log("note: not deploying because build type is '%v'. Use --force-deploy to override.", b.cmakeBuildType)
		}
	}

	return b.err
}

var defaultActions = Actions{Build: true, Test: true, Deploy: true}

type Actions struct {
	// try to keep fields in execution order
	Clean  bool
	GenPGO bool
	Build  bool
	Test   bool
	Bundle bool
	Deploy bool
}

func (v Actions) String() string {
	actions := []string{}
	r := reflect.ValueOf(v)
	for i, n := 0, r.Type().NumField(); i < n; i++ {
		if r.Field(i).Bool() {
			actions = append(actions, strings.ToLower(r.Type().Field(i).Name))
		}
	}
	return fmt.Sprint(actions)
}

type Builder struct {
	isVerbose       bool
	actions         Actions
	forceDeploy     bool
	skipP4Reconcile bool
	useUBA          bool
	tools           Tools
	paths           RootPaths
	testPatterns    []string // the test globs as given on the command line, used in log messages
	testPaths       []string // absolute paths of the lit tests to run, empty for the whole suite
	err             error
	stepDepth       int
	cmakeBuildType  string // debug, release, etc
}

func (v LLVMVersion) name() string { return fmt.Sprintf("llvm-%d", v.major) }

func (v LLVMVersion) bootstrapDir(paths RootPaths) string {
	if v.bootstrapVersion != "" {
		return path.Join(paths.UESdksRoot, "HostWin64/Win64/LLVM", v.bootstrapVersion)
	}
	return paths.Bootstrap
}

// pathReplacements returns template paths with this version's bootstrap compiler.
func (v LLVMVersion) pathReplacements(paths RootPaths) map[string]string {
	replacements := structToMap(paths)
	replacements["Bootstrap"] = v.bootstrapDir(paths)
	return replacements
}

// buildNinja returns the ninja executable used to build the `all` target. That
// is UbaNinja.exe, distributed via Horde, when -uba is set, and local ninja
// otherwise.
// The cmake configure and install steps always run locally, not via UbaNinja.
func (b *Builder) buildNinja() string {
	if b.useUBA {
		return b.tools.ubaNinja
	}
	return b.tools.ninja
}

func (v LLVMVersion) String() string { return v.name() }

// gitTag returns the upstream LLVM release tag this toolchain is built from,
// derived from the major/minor/patch version (for example 23/1/5 yields
// "llvmorg-23.1.5"). The build fetches this tag and applies the patch set on top.
func (v LLVMVersion) gitTag() string {
	return fmt.Sprintf("llvmorg-%d.%d.%d", v.major, v.minor, v.patch)
}

// semver returns the semantic version of the upstream Clang this toolchain forks
// from (for example "23.1.5"). It is written to the deployed build version file,
// where UnrealBuildTool validates it against the version the compiler
// independently reports.
func (v LLVMVersion) semver() string {
	return fmt.Sprintf("%d.%d.%d", v.major, v.minor, v.patch)
}

// realSysrootDir returns the unpacked sysroot the compiler builds against, as a
// real filesystem path. ensureSysrootExtracted unpacks it from the store's
// archive, so the store itself holds archives alone and never an unpacked tree
// that a case-insensitive Perforce server would strip headers from.
//
// Keyed by distro tag rather than LLVM version, since every toolchain built
// against a generation shares the sysroot and per-version copies would duplicate
// a gigabyte. The store keeps per-host trees for their host-specific bin/
// tools, and the compiler build needs only the shared sysroot
// content, so HostWin64 is as good as either.
func (b *Builder) realSysrootDir(llvmVersion LLVMVersion) string {
	return path.Join(b.paths.Intermediate, "sysroots", llvmVersion.sysrootTag, "HostWin64")
}

// sysrootDir returns realSysrootDir expressed via substDrive, so that the paths
// cmake records into compiled outputs are stable across drives and checkouts.
// Use realSysrootDir for file operations, this for anything handed to cmake.
func (b *Builder) sysrootDir(llvmVersion LLVMVersion) string {
	return b.substRoot() + strings.TrimPrefix(b.realSysrootDir(llvmVersion), b.paths.ProjectRoot)
}

// substRoot returns the spelling of the project root in every path handed to
// cmake. That is substDrive on Windows, where ensureSubst maps it onto the
// project root. Elsewhere it is the project root itself, and the
// -ffile-prefix-map flags built from EPIC_CLANG_PROJECT_ROOT keep the root out
// of compiled output.
func (b *Builder) substRoot() string {
	if nativeHost.os == platform.Windows {
		return substDrive
	}
	return b.paths.ProjectRoot
}

// ensureSysrootExtracted unpacks the HostWin64 sysroot archive into the
// intermediate directory, if it is not already there for this archive.
//
// Re-extracting costs about a gigabyte of writes and would touch every mtime,
// forcing a full rebuild, so the work is skipped when the stamp recorded beside
// the tree still matches the archive's size and modification time. Replacing
// the archive with a new sysroot generation therefore re-extracts; re-running
// the build does not.
func (b *Builder) ensureSysrootExtracted(llvmVersion LLVMVersion) error {
	archive := b.sysrootArchive(llvmVersion, windowsX64)
	info, err := os.Stat(archive)
	if err != nil {
		return fmt.Errorf("sysroot archive for toolchain %v not found at '%v'.\n"+
			"Produce it with Engine/Build/BatchFiles/Linux/Toolchain/RunMe.sh, then place\n"+
			"sysroot-%v-HostWin64.zip in '%v/%v/'.\n"+
			"Alternatively point UE_SYSROOTS_ROOT at a store that contains it.\n"+
			"Sysroot store currently: '%v'",
			llvmVersion.toolchainVersion(), archive,
			llvmVersion.sysrootTag, b.paths.SysrootsRoot, llvmVersion.sysrootTag,
			b.paths.SysrootsRoot)
	}

	dst := b.realSysrootDir(llvmVersion)
	stamp := dst + ".stamp"
	want := fmt.Sprintf("%v %v", info.Size(), info.ModTime().UTC().Format(time.RFC3339Nano))
	if isDir(dst) {
		if got, err := os.ReadFile(stamp); err == nil && string(got) == want {
			return nil
		}
	}

	return b.do(fmt.Sprintf("extracting sysroot '%v'", llvmVersion.sysrootTag), func() error {
		if err := os.RemoveAll(dst); err != nil {
			return fmt.Errorf("failed to clear '%v': %w", dst, err)
		}
		if err := os.Remove(stamp); err != nil && !os.IsNotExist(err) {
			return fmt.Errorf("failed to clear '%v': %w", stamp, err)
		}
		// Case sensitivity for the same reason bundling needs it, so that the
		// extracted tree is a faithful copy of the archive. Nothing in LLVM
		// includes the case-colliding headers, but a tree that quietly differs
		// from its archive is a bad thing to hand a compiler.
		if err := b.mkdirCaseSensitive(dst); err != nil {
			return err
		}
		for _, triple := range []string{tripleLinuxX64, tripleLinuxArm64} {
			target := path.Join(dst, triple)
			if err := b.mkdirCaseSensitive(target); err != nil {
				return err
			}
			if err := b.extractSysrootTarget(archive, "HostWin64", triple, target); err != nil {
				return fmt.Errorf("failed to extract %v from '%v': %w", triple, archive, err)
			}
		}
		return os.WriteFile(stamp, []byte(want), 0666)
	})
}

// sysrootHostDir returns the sysroot tree for a specific build host, e.g.
// <store>/rockylinux8/HostLinux. Unlike sysrootDir — which always resolves
// HostWin64 because compilation happens on Windows — bundling needs every host's
// tree, since each carries its own host-native GNU cross tools in bin/.
func (b *Builder) sysrootHostDir(llvmVersion LLVMVersion, host HostType) string {
	return path.Join(b.paths.SysrootsRoot, llvmVersion.sysrootTag, host.sysrootDirName())
}

// builds the specific LLVM version
func (b *Builder) build(llvmVersion LLVMVersion) error {
	if err := b.ensureSubst(llvmVersion); err != nil {
		return err
	}
	defer b.tearDownSubst()

	// The sysroot is an input this script never creates, and the store may hold
	// several generations. Resolving it up front means a missing or stale one
	// fails here, naming the toolchain version and how to produce it, rather
	// than surfacing later as a confusing compile error.
	//
	// Only the actions that read the unpacked tree need it. Compiling passes it
	// as CAREFULLY_REDIST_DIR and lit as SYSROOT_*_DIR, while bundling stages
	// straight from the archive, so unpacking a gigabyte for a bundle-only run
	// would be wasted.
	//
	// Only a Windows machine builds for Linux targets, so only it needs one.
	if (b.actions.Build || b.actions.Test) && nativeHost.os == platform.Windows {
		if err := b.ensureSysrootExtracted(llvmVersion); err != nil {
			return err
		}
	}

	if err := b.syncLLVMSource(llvmVersion); err != nil {
		return err
	}

	// rpmalloc is only linked into the Windows x64 host (see buildClang).
	if nativeHost == windowsX64 {
		if atHead, _ := b.isHeadAt(b.paths.RpmallocSource, rpmallocGitTag); !atHead {
			b.do("syncing rpmalloc source", func() error {
				return b.syncRpmallocSource()
			})
		}
	}

	buildRuntimes := func() {
		if b.actions.Clean || b.actions.Build {
			for _, target := range compilerRTTargets {
				b.do(fmt.Sprintf("building compiler-rt for %v", target.triple), func() error {
					return b.buildCompilerRT(llvmVersion, target)
				})
			}
		}

		if b.actions.Clean || b.actions.Build {
			for _, target := range libCxxTargets {
				b.do(fmt.Sprintf("building libc++ for %v", target.triple), func() error {
					return b.buildLibCxx(llvmVersion, target)
				})
			}
		}
	}

	// The Windows and Linux runtimes are built by the bootstrap compiler, so
	// they come first. The Darwin runtimes are built by the Mac host compiler,
	// as upstream builds them, so on a Mac they come after it.
	if nativeHost.os != platform.Mac {
		buildRuntimes()
	}

	// The PGO-instrumented native (Windows x64) build. Its profile is generated
	// by running the instrumented compiler and is reused by every Windows host,
	// including the cross-built arm64 host.
	if nativeHost == windowsX64 && (b.actions.Clean || (b.actions.GenPGO && llvmVersion.profdata != "")) {
		b.do("PGO-instrumented clang for windows", func() error {
			cfg := ClangBuildConfig{
				Version:           llvmVersion,
				Host:              windowsX64,
				IsPGOInstrumented: true,
			}

			if err := b.buildClang(cfg); err != nil {
				return err
			}

			if b.actions.GenPGO && llvmVersion.profdata != "" {
				err := b.do("generating PGO profdata", func() error {
					return b.generatePGOProfdata(cfg)
				})
				if err != nil {
					return err
				}
			}

			return nil
		})
	}

	// Build each host toolchain. The native host comes first: it builds natively
	// and its build directory supplies the native LLVM tools (tblgen, etc.) that
	// the cross-built hosts consume via LLVM_NATIVE_TOOL_DIR. Tests only run for
	// the Windows x64 host.
	if b.actions.Clean || b.actions.Build || b.actions.Test {
		for _, host := range hostsToBuild {
			b.do(fmt.Sprintf("clang for %v", host), func() error {
				cfg := ClangBuildConfig{
					Version: llvmVersion,
					Host:    host,
				}
				// Windows hosts consume the PGO profile; it is host-architecture
				// independent, so the arm64 host reuses the x64-generated data.
				if host.os == platform.Windows && llvmVersion.profdata != "" {
					cfg.PGOTarget = path.Join(b.paths.ProfDataDir, llvmVersion.profdata)
				}
				if err := b.buildClang(cfg); err != nil {
					return err
				}
				if b.actions.Test && host == windowsX64 {
					if err := b.testClang(cfg); err != nil {
						return err
					}
				}
				return nil
			})
		}
	}

	if nativeHost.os == platform.Mac {
		buildRuntimes()
		// The suite compiles for Windows and Linux targets, against the Windows
		// SDK headers and the Linux sysroots that only the Windows build has.
		if b.actions.Test {
			b.log("note: not running the lit tests, which run on a Windows x64 machine only")
		}
	}

	// Assemble distributable bundles. Separate from the build loop above: a
	// bundle merges the sysroot with a finished clang and libc++ install, so
	// every host's build must have completed first.
	if b.actions.Bundle {
		for _, host := range hostsToBuild {
			if host.arch != platform.X64 || host.os == platform.Mac {
				b.log("bundle: skipping %v (Windows and Linux x64 hosts only for now)", host)
				continue
			}
			b.do(fmt.Sprintf("bundle for %v", host), func() error {
				root, err := b.assembleBundle(llvmVersion, host)
				if err != nil {
					return err
				}
				return b.writeBundleArchives(llvmVersion, host, root)
			})
		}
	}

	return b.err
}

// An enumerator of build target types
type BuildTarget string

const (
	compilerRT = BuildTarget("compiler-rt")
	clang      = BuildTarget("clang")
	libCxx     = BuildTarget("libcxx")
)

// maps substDrive onto the project root. We map at the project root (not at
// the per-LLVM intermediate dir) so that every source file fed into the build
// sits under a path with the same drive letter on every developer's machine —
// this includes rpmalloc and the EpicClang Compiler sources, both of which live
// under {ProjectRoot} but outside the LLVM checkout. Without this, cmake mangles the
// out-of-tree absolute source paths into per-drive output dirs, and the mangled
// string is recorded in each .obj's COFF symbol table, defeating byte-identicality.
//
// If substDrive is already mapped, the PID file under paths.Intermediate
// decides how to proceed.
//
//   - With no PID file, another tool owns the mapping, so refuse to start.
//   - With a PID file whose owner is gone, the owning build crashed or was
//     interrupted without running its teardown, so reclaim the mapping.
//   - With a PID file whose owner is alive, a concurrent build is in progress,
//     so poll until it finishes and then proceed.
//
// Paired with tearDownSubst at build() exit so the alias does not leak across
// branch switches.
func (b *Builder) ensureSubst(llvmVersion LLVMVersion) error {
	if nativeHost.os != platform.Windows {
		return nil // see substRoot
	}
	lastWaitedPID := 0
	for {
		existing, err := substMapping()
		if err != nil {
			return err
		}
		if existing == "" {
			break
		}

		info, err := readBuildPIDFile(b.buildPIDFilePath())
		if err != nil {
			return err
		}
		if info == nil {
			return fmt.Errorf(
				"refusing to start build: %v is already subst'd to %v but no %v is present.\n"+
					"This mapping was not created by build.go (or %v was deleted). Investigate before continuing.\n"+
					"If you are sure no other tool needs %v, run 'subst %v /D' to clear the mapping.",
				substDrive, existing, b.buildPIDFilePath(), b.buildPIDFilePath(), substDrive, substDrive)
		}

		alive, err := isProcessAlive(info.PID, info.ImageName)
		if err != nil {
			return fmt.Errorf("could not determine whether PID %d is still running: %w", info.PID, err)
		}
		if !alive {
			b.log("reclaiming stale subst %v -> %v from PID %d (no longer running)", substDrive, existing, info.PID)
			if out, err := exec.Command("subst", substDrive, "/D").CombinedOutput(); err != nil {
				return fmt.Errorf("'subst %v /D' failed: %w\n%s", substDrive, err, out)
			}
			if err := os.Remove(b.buildPIDFilePath()); err != nil && !os.IsNotExist(err) {
				return fmt.Errorf("failed to remove stale PID file: %w", err)
			}
			continue
		}

		if info.PID != lastWaitedPID {
			b.log("another build (PID %d) holds %v -> %v; waiting for it to finish (Ctrl-C to abort)", info.PID, substDrive, existing)
			lastWaitedPID = info.PID
		}
		time.Sleep(waitPollInterval)
	}

	realDir := b.paths.ProjectRoot
	nativeDir := strings.ReplaceAll(realDir, "/", `\`)

	b.log("creating subst mapping %v -> %v", substDrive, nativeDir)

	out, err := exec.Command("subst", substDrive, nativeDir).CombinedOutput()
	if err != nil {
		return fmt.Errorf("'subst %v %v' failed: %w\n%s", substDrive, nativeDir, err, out)
	}

	if err := writeBuildPIDFile(b.buildPIDFilePath()); err != nil {
		// Roll back the mapping we just created so we don't strand it.
		_ = exec.Command("subst", substDrive, "/D").Run()
		return fmt.Errorf("failed to write %v: %w", b.buildPIDFilePath(), err)
	}
	return nil
}

// buildPIDFilePath returns the path to the PID file that records the owner
// of substDrive. Lives under paths.Intermediate (outside the depot) so it
// is not visible to p4 reconcile.
func (b *Builder) buildPIDFilePath() string {
	return path.Join(b.paths.Intermediate, buildPIDFileName)
}

// buildPIDFile is the JSON content of buildPIDFileName. ImageName is the
// owning process's executable basename (e.g. "build.exe"). Pairing it with
// PID guards against PID recycling: after the original process exits,
// Windows is free to reassign its PID to an unrelated process whose image
// name will not match what we wrote.
type buildPIDFile struct {
	PID       int    `json:"pid"`
	ImageName string `json:"image_name"`
}

func writeBuildPIDFile(filePath string) error {
	exe, err := os.Executable()
	if err != nil {
		return fmt.Errorf("could not query own executable path: %w", err)
	}
	data, err := json.Marshal(buildPIDFile{PID: os.Getpid(), ImageName: filepath.Base(exe)})
	if err != nil {
		return err
	}
	return os.WriteFile(filePath, data, 0644)
}

// readBuildPIDFile returns the parsed PID file, or (nil, nil) if it does
// not exist. Parse errors surface so a corrupted file does not get
// silently overwritten.
func readBuildPIDFile(path string) (*buildPIDFile, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var f buildPIDFile
	if err := json.Unmarshal(data, &f); err != nil {
		return nil, fmt.Errorf("malformed %v: %w", path, err)
	}
	return &f, nil
}

// substMapping returns the path that substDrive is currently mapped to, or
// "" if substDrive is not mapped. Used to detect concurrent build attempts.
func substMapping() (string, error) {
	out, err := exec.Command("subst").CombinedOutput()
	if err != nil {
		return "", fmt.Errorf("failed to query subst mappings: %w\n%s", err, out)
	}
	// `subst` lines look like "L:\: => A:\FNMain". Match against substDrive
	// followed by `\:` so we don't false-positive on (say) "LL:".
	prefix := substDrive + `\: => `
	scanner := bufio.NewScanner(bytes.NewReader(out))
	for scanner.Scan() {
		if line := scanner.Text(); strings.HasPrefix(line, prefix) {
			return strings.TrimPrefix(line, prefix), nil
		}
	}
	return "", nil
}

// removes any mapping on substDrive and the PID file that tracks ownership.
// Safe to call when no mapping is active. Called via defer at script exit so
// developers who hop between branches do not end up with a stale alias
// pointing at the previous checkout.
func (b *Builder) tearDownSubst() {
	if nativeHost.os != platform.Windows {
		return
	}
	if err := exec.Command("subst", substDrive, "/D").Run(); err == nil {
		b.log("removed subst mapping %v", substDrive)
	}
	if err := os.Remove(b.buildPIDFilePath()); err != nil && !os.IsNotExist(err) {
		b.log("warning: failed to remove %v: %v", b.buildPIDFilePath(), err)
	}
}

// isProcessAlive reports whether a process with the given PID is currently
// running AND has the given image name. The image-name check guards against
// PID recycling: if the original process exited and Windows handed the PID
// to an unrelated new process, that process's image name will not match.
//
// We use `tasklist` rather than OpenProcess+GetProcessTimes because
// OpenProcess returns ACCESS_DENIED across elevation / integrity-level
// boundaries even for same-user processes (e.g. one shell elevated, the
// other not), which produces false errors and breaks the wait-or-reclaim
// flow. tasklist enumerates without needing process handles.
func isProcessAlive(pid int, imageName string) (bool, error) {
	out, err := exec.Command("tasklist", "/FI", fmt.Sprintf("PID eq %d", pid), "/FO", "CSV", "/NH").CombinedOutput()
	if err != nil {
		// A non-zero exit (ExitError) is not fatal: some Windows versions /
		// locales return non-zero when the filter matches nothing. Fall
		// through and let the output parse below decide. Anything else
		// (executable missing, permissions on tasklist itself) is a real
		// failure to surface.
		if _, ok := err.(*exec.ExitError); !ok {
			return false, fmt.Errorf("tasklist failed to run: %w\n%s", err, out)
		}
	}
	// Output is one of:
	//   "image.exe","12345","Console","1","12,345 K"\r\n
	// or, when no process matches:
	//   INFO: No tasks are running which match the specified criteria.\r\n
	text := strings.TrimSpace(string(out))
	if !strings.HasPrefix(text, `"`) {
		return false, nil
	}
	closingQuote := strings.IndexByte(text[1:], '"')
	if closingQuote < 0 {
		return false, fmt.Errorf("could not parse tasklist output: %q", text)
	}
	image := text[1 : 1+closingQuote]
	// Windows filenames are case-insensitive.
	return strings.EqualFold(image, imageName), nil
}

// realIntermediateDir returns the on-disk path that holds source and build
// artifacts for the given LLVM version. Use this for filesystem operations
// (mkdir, copy, p4) that should not depend on the substDrive alias being
// mapped; everywhere else go through intermediateDir, which returns the
// substDrive equivalent so that paths recorded into compiled outputs are
// stable across drives.
func (b *Builder) realIntermediateDir(llvmVersion LLVMVersion) string {
	return uepaths.LLVMDir(b.paths.ProjectRoot, llvmVersion.major)
}

// returns the root intermediate directory path used to hold the source and
// build artifacts for the given LLVM version, expressed via substDrive so
// that cmake records a drive-independent absolute path. ensureSubst must
// have been called before any file operation through this path.
func (b *Builder) intermediateDir(llvmVersion LLVMVersion) string {
	return b.substRoot() + strings.TrimPrefix(b.realIntermediateDir(llvmVersion), b.paths.ProjectRoot)
}

// returns the source directory path for the given LLVM version.
func (b *Builder) sourceDir(llvmVersion LLVMVersion) string {
	return path.Join(b.intermediateDir(llvmVersion), "source")
}

// targetTree returns the per-target, per-build-type, per-sysroot directory name
// beneath the LLVM version directory, e.g. "clang-release-rockylinux8".
//
// The sysroot tag is part of the name so that two toolchains built from the same
// LLVM version against different sysroot generations do not share object files.
// Everything that compiles for a Linux target consumes the sysroot, and the
// Linux-hosted compilers are cross-built against it, so the trees genuinely
// differ; without the tag the second build would overwrite the first in place and
// still look like it succeeded. The shared source checkout stays above this, at
// intermediateDir/source.
func (b *Builder) targetTree(llvmVersion LLVMVersion, target BuildTarget) string {
	return fmt.Sprintf("%v-%v-%v", target, b.cmakeBuildType, llvmVersion.sysrootTag)
}

// returns the build directory path for the given LLVM version.
func (b *Builder) buildDir(llvmVersion LLVMVersion, target BuildTarget, flavor string) string {
	return path.Join(b.intermediateDir(llvmVersion), b.targetTree(llvmVersion, target), "build", flavor)
}

// returns the install directory path for the given LLVM version. Use this in
// cmake-facing contexts (CMAKE_INSTALL_PREFIX) where the path is recorded
// into compiled outputs and must therefore go through substDrive.
func (b *Builder) installDir(llvmVersion LLVMVersion, target BuildTarget, flavor string) string {
	return path.Join(b.intermediateDir(llvmVersion), b.targetTree(llvmVersion, target), "install", flavor)
}

// realInstallDir returns the on-disk install directory, bypassing substDrive.
// Use this when the path is just being passed to filesystem operations
// (file copies, p4 ops) that don't bake it into any compiled output.
func (b *Builder) realInstallDir(llvmVersion LLVMVersion, target BuildTarget, flavor string) string {
	return uepaths.InstallDir(b.paths.ProjectRoot, llvmVersion.major, string(target), b.cmakeBuildType, llvmVersion.sysrootTag, flavor)
}

// bundleStageDir returns the staging directory for an assembled toolchain
// bundle, e.g. <intermediate>/bundle/HostWin64/v27_clang-23.1.5-rockylinux8.
// The version directory is the bundle root: the Linux tarball stores it as its
// single top-level entry, and NSIS packages its contents.
//
// Uses realIntermediateDir, not intermediateDir: these paths are only handed to
// filesystem operations, never baked into compiled output, so they must bypass
// substDrive (see the comment on realInstallDir above).
func (b *Builder) bundleStageDir(llvmVersion LLVMVersion, host HostType) string {
	return path.Join(b.realIntermediateDir(llvmVersion), "bundle",
		host.sysrootDirName(), llvmVersion.toolchainVersion())
}

// bundleOutputDir returns where finished distributable archives are written,
// e.g. <intermediate>/bundle/out. Kept beside the staging trees rather than in
// the deploy directory: these are release artifacts for the CDN and the
// installer, not files that go into Perforce.
func (b *Builder) bundleOutputDir(llvmVersion LLVMVersion) string {
	return path.Join(b.realIntermediateDir(llvmVersion), "bundle", "out")
}

// deployVersionDir returns the P4 deploy directory for the host operating
// system and LLVM version, e.g. Engine/Binaries/Win64/EpicClang/23. Beneath it,
// host compiler binaries live under bin/<hostArch>, the shared clang resource
// headers under include, and the per-target compiler-rt runtimes under
// lib/<targetArch>.
func (b *Builder) deployVersionDir(host HostType, llvmVersion LLVMVersion) string {
	return path.Join(host.deployRoot(b.paths), strconv.Itoa(llvmVersion.major))
}

// hostBinDir returns the deploy directory for a specific host's compiler
// binaries, e.g. Engine/Binaries/Win64/EpicClang/23/bin/arm64. The category
// (bin) comes before the architecture, matching the lib/<arch> runtime layout.
func (b *Builder) hostBinDir(host HostType, llvmVersion LLVMVersion) string {
	return path.Join(b.deployVersionDir(host, llvmVersion), "bin", string(host.arch))
}

// deployIncludeDir returns the shared clang resource-header directory for a host
// operating system, e.g. Engine/Binaries/Win64/EpicClang/23/include. It is
// stored once per OS root and shared across host architectures.
func (b *Builder) deployIncludeDir(host HostType, llvmVersion LLVMVersion) string {
	return path.Join(b.deployVersionDir(host, llvmVersion), "include")
}

// deployTargetLibDir returns the compiler-rt runtime directory for a target
// architecture beneath a host OS root, e.g.
// Engine/Binaries/Win64/EpicClang/23/lib/x64. The target OS is implied by the
// root (Win64 -> Windows targets, Linux -> Linux targets), so only the target
// architecture distinguishes the runtimes here.
func (b *Builder) deployTargetLibDir(host HostType, llvmVersion LLVMVersion, targetArch platform.Arch) string {
	return path.Join(b.deployVersionDir(host, llvmVersion), "lib", string(targetArch))
}

// returns the test output directory path for the given LLVM version.
func (b *Builder) testDir(llvmVersion LLVMVersion, target BuildTarget, flavor string) string {
	return path.Join(b.intermediateDir(llvmVersion), b.targetTree(llvmVersion, target), "test", flavor)
}

// buildVersionFileName is the file UnrealBuildTool reads from a deployed EpicClang
// version directory to recover the version and build id.
// See Engine/Source/Programs/UnrealBuildTool/Platform/Clang/EpicClangVersion.cs.
const buildVersionFileName = "Build.version"

// computeBuildId returns a short, deterministic identifier for the EpicClang fork
// built for llvmVersion. It hashes the upstream tag together with every
// Epic-controlled input: the CMake configuration, the LLVM patch set for this
// version, and the AutoRTFM/EpicTSAN source overlays. The synced upstream LLVM
// tree is intentionally excluded (it is fully pinned by gitTag), as is any
// generated file, so the id changes exactly when our fork changes and is
// byte-stable across rebuilds, across checkouts, and across hosts. It is forced
// into the compiler's version-control revision (so it appears in the version
// string and in PCH validation) and written to the deployed build version file,
// so UnrealBuildTool can key its caches on the precise compiler build.
func (b *Builder) computeBuildId(llvmVersion LLVMVersion) (string, error) {
	h := sha256.New()
	fmt.Fprintf(h, "tag\x00%s\x00", llvmVersion.gitTag())
	for _, dir := range []string{
		b.paths.CMakeFiles,
		path.Join(b.paths.PatchDir, llvmVersion.patchDir),
		path.Join(b.paths.EpicClang, "Source"),
	} {
		// Label each root so that identically named files in different roots cannot
		// hash to the same stream.
		fmt.Fprintf(h, "root\x00%s\x00", path.Base(dir))
		if err := hashDirInto(h, dir); err != nil {
			return "", fmt.Errorf("failed to hash '%v' for build id:\n%w", dir, err)
		}
	}
	return fmt.Sprintf("%x", h.Sum(nil))[:16], nil
}

// writeBuildVersionFile writes the EpicClang build version file into the deploy
// version directory for the given host OS root (for example
// Engine/Binaries/Win64/EpicClang/23/Build.version). The file is architecture
// independent: one per host OS root, alongside the shared include/ and lib/
// trees. UnrealBuildTool reads it to key its build caches on the exact compiler
// build and to validate the deployed semantic version.
func (b *Builder) writeBuildVersionFile(host HostType, llvmVersion LLVMVersion) error {
	buildId, err := b.computeBuildId(llvmVersion)
	if err != nil {
		return err
	}
	dir := b.deployVersionDir(host, llvmVersion)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return fmt.Errorf("failed to create '%v'\n%w", dir, err)
	}
	file := path.Join(dir, buildVersionFileName)
	contents := fmt.Sprintf("Version=%s\nBuildId=%s\n", llvmVersion.semver(), buildId)
	if err := os.WriteFile(file, []byte(contents), 0o644); err != nil {
		return fmt.Errorf("failed to write '%v'\n%w", file, err)
	}
	return nil
}

// substedCmakeArgs rewrites every reference to the real project root (in
// either forward-slash or backslash form) to the substDrive equivalent.
// Catches both the expanded ${VAR}-derived paths (sourceDir, buildDir, ZLib,
// EpicClang, …) and the literal -I / -fmacro-prefix-map flags built from
// b.paths.ProjectRoot directly into CMAKE_C_FLAGS / CMAKE_CXX_FLAGS, so cmake
// sees only drive-independent absolute paths and the .obj output paths it
// derives from them are stable across drives.
func (b *Builder) substedCmakeArgs(args []string) []string {
	if nativeHost.os != platform.Windows {
		return args
	}
	realRoot := filepath.ToSlash(b.paths.ProjectRoot)
	nativeRoot := filepath.FromSlash(realRoot)
	out := make([]string, len(args))
	for i, arg := range args {
		arg = strings.ReplaceAll(arg, realRoot, substDrive)
		arg = strings.ReplaceAll(arg, nativeRoot, substDrive)
		out[i] = arg
	}
	return out
}

// asmSimulateIDMSVC pins CMAKE_ASM_SIMULATE_ID for the clang-cl based Windows
// configurations, which is what keeps the generated ninja files stable.
//
// cmGlobalNinjaGenerator picks backslashes or forward slashes for the paths in
// build.ninja by treating any compiler whose id ends in "Clang" as GCC-like
// unless CMAKE_<LANG>_SIMULATE_ID is "MSVC", and CMakeDetermineASMCompiler does
// not persist that variable the way C and CXX do. The configure that detects the
// compilers therefore picks backslashes while later runs over the same cache
// pick forward slashes, and ninja re-runs cmake on any input change, so the tree
// flips spelling and rebuilds everything.
//
// That is not cosmetic. Clang hashes the main file path as spelled on the
// command line into the MS-ABI mangling of anonymous namespaces, and no
// prefix-map rewrites it, so the two spellings give different objects from
// identical sources.
const asmSimulateIDMSVC = `-DCMAKE_ASM_SIMULATE_ID=MSVC`

// windowsLinkerFlags are the lld-link options shared by every Windows link the
// build performs, for both the .exe and the .dll outputs.
//
// /Brepro makes lld-link write a hash of the image contents into the COFF
// header's TimeDateStamp and the matching field of each IMAGE_DEBUG directory
// entry, in place of the wall-clock time. That keeps the images reproducible and
// gives each a distinct stamp.
//
// Do not add a /timestamp: option alongside it. lld-link honors whichever comes
// last, and an explicit /timestamp: clears the repro flag, pinning the field to
// one value across every image a build produces.
//
// /PDBALTPATH:%_PDB% embeds the PDB basename rather than the absolute build path
// in the IMAGE_DEBUG directory's RSDS entry.
const windowsLinkerFlags = `/Brepro /PDBALTPATH:%_PDB%`

// performs a git fetch of the LLVM source and syncs patches between the source
// commits and the P4 patch directory.
// Each patch file corresponds to one commit on top of the LLVM tag.
func (b *Builder) syncLLVMSource(llvmVersion LLVMVersion) error {
	sourceDir := b.sourceDir(llvmVersion)
	intermediateDir := b.intermediateDir(llvmVersion)
	patchDirPath := path.Join(b.paths.PatchDir, llvmVersion.patchDir)
	cachePath := path.Join(intermediateDir, "source-patch-cache.json")

	// Ensure the tag is reachable from HEAD.
	// If the tag is already an ancestor of HEAD, preserve existing commits.
	if !b.isTagAncestor(sourceDir, llvmVersion.gitTag()) {
		b.do(fmt.Sprintf("fetching llvm revision '%v'", llvmVersion.gitTag()), func() error {
			return b.fetchTag(b.paths.LLVMCleanRepo, llvmGitRepo, llvmVersion.gitTag())
		})
		b.do("checking out source", func() error {
			return b.checkoutTag(sourceDir, b.paths.LLVMCleanRepo, llvmVersion.gitTag())
		})
	}

	// Dirty working tree check.
	out, err := b.invoke(b.tools.git, sourceDir, "status", "--porcelain")
	if err != nil {
		return fmt.Errorf("failed to check working tree status:\n%w", err)
	}
	if strings.TrimSpace(out) != "" {
		if b.actions.Deploy || b.actions.Bundle {
			return fmt.Errorf("LLVM source has uncommitted changes and deploy or bundle is active.\n" +
				"Please commit or stash your changes before building with deploy or bundle.")
		}
		b.log("WARNING: LLVM source has uncommitted changes that will not be captured in patches")
	}

	// Gather state from both sides.
	// "source" = git commits on the LLVM checkout above the tag.
	// "P4 patches" = patch files in the patchDirPath directory.
	sourcePatches, err := b.generateSourcePatches(sourceDir, llvmVersion.gitTag())
	if err != nil {
		return err
	}

	p4Patches, err := readPatches(patchDirPath)
	if err != nil {
		return fmt.Errorf("failed to read P4 patch directory '%v':\n%w", patchDirPath, err)
	}

	cachedEntries, err := loadPatchCache(cachePath)
	if err != nil {
		return err
	}

	// Per-CL sync with merge.
	nSource := len(sourcePatches)
	nP4 := len(p4Patches)
	nCached := len(cachedEntries)
	nMax := max(nSource, nP4, nCached)

	if nSource == 0 && nP4 == 0 {
		b.verbose("source matches tag '%v', no patches to apply", llvmVersion.gitTag())
		return savePatchCache(cachePath, nil)
	}

	// When one side is empty, skip per-CL comparison entirely.
	// An empty source means "apply P4 patches"; empty P4 means "export source patches".
	if nSource == 0 && nP4 > 0 {
		b.verbose("source at tag, applying %d P4 patches", nP4)
		return b.applyAndCachePatches(sourceDir, patchDirPath, llvmVersion, p4Patches, cachePath, true, false)
	}
	if nSource > 0 && nP4 == 0 {
		b.verbose("no P4 patches, exporting %d source patches", nSource)
		return b.applyAndCachePatches(sourceDir, patchDirPath, llvmVersion, sourcePatches, cachePath, false, true)
	}

	// Build the patch series by comparing per-position.
	var patches []patchFile
	needsSourceUpdate := false
	needsP4Update := false

	for i := range nMax {
		var hasSrc, hasP4, hasCached bool
		var src, p4 patchFile
		var cachedHash string

		if i < nSource {
			hasSrc = true
			src = sourcePatches[i]
		}
		if i < nP4 {
			hasP4 = true
			p4 = p4Patches[i]
		}
		if i < nCached {
			hasCached = true
			cachedHash = cachedEntries[i].Hash
		}

		srcHash := ""
		if hasSrc {
			srcHash = hashPatch(src.content)
		}
		p4Hash := ""
		if hasP4 {
			p4Hash = hashPatch(p4.content)
		}

		switch {
		case hasSrc && hasP4 && srcHash == p4Hash:
			// In sync at this position.
			patches = append(patches, src)

		case hasSrc && !hasP4:
			if hasCached {
				// Was in cache but removed from P4 → P4 deleted it.
				// Was in cache and in source → source kept it but P4 removed it.
				// Respect the deletion unless source also changed it.
				if srcHash == cachedHash {
					b.log("patch %d deleted from P4, removing from source", i+1)
					needsSourceUpdate = true
					// Don't add to patches (deleted).
				} else {
					// Source modified a patch that P4 deleted. Conflict.
					choice, err := promptConflictResolution(i+1, "", "source modified but P4 deleted")
					if err != nil {
						return err
					}
					if choice == chooseSource {
						b.log("patch %d: keeping source version (modified)", i+1)
						patches = append(patches, src)
						needsP4Update = true
					} else {
						b.log("patch %d: keeping P4 deletion", i+1)
						needsSourceUpdate = true
						// Don't add to patches (deleted).
					}
				}
			} else {
				// New patch from source (not in cache or P4).
				b.log("new source patch %d: %v", i+1, src.name)
				patches = append(patches, src)
				needsP4Update = true
			}

		case !hasSrc && hasP4:
			if hasCached {
				// Was in cache but removed from source → source deleted it.
				if p4Hash == cachedHash {
					b.log("patch %d deleted from source, removing from P4", i+1)
					needsP4Update = true
					// Don't add to patches (deleted).
				} else {
					// P4 modified a patch that source deleted. Conflict.
					choice, err := promptConflictResolution(i+1, "", "P4 modified but source deleted")
					if err != nil {
						return err
					}
					if choice == chooseSource {
						b.log("patch %d: keeping source deletion", i+1)
						needsP4Update = true
						// Don't add to patches (deleted).
					} else {
						b.log("patch %d: keeping P4 version (modified)", i+1)
						patches = append(patches, p4)
						needsSourceUpdate = true
					}
				}
			} else {
				// New patch from P4 (not in cache or source).
				b.log("new P4 patch %d: %v", i+1, p4.name)
				patches = append(patches, p4)
				needsSourceUpdate = true
			}

		case hasSrc && hasP4:
			// Both exist but differ. Determine which changed using cache.
			srcChanged := !hasCached || srcHash != cachedHash
			p4Changed := !hasCached || p4Hash != cachedHash

			switch {
			case srcChanged && p4Changed:
				desc := "both source and P4 modified this patch"
				if !hasCached {
					desc = "both source and P4 have different versions and no cached base exists"
				}
				choice, err := promptConflictResolution(i+1, src.name, desc)
				if err != nil {
					return err
				}
				if choice == chooseSource {
					b.log("patch %d: keeping source version", i+1)
					patches = append(patches, src)
					needsP4Update = true
				} else {
					b.log("patch %d: keeping P4 version", i+1)
					patches = append(patches, p4)
					needsSourceUpdate = true
				}
			case srcChanged:
				b.log("patch %d changed in source, updating P4", i+1)
				patches = append(patches, src)
				needsP4Update = true
			case p4Changed:
				b.log("patch %d changed in P4, updating source", i+1)
				patches = append(patches, p4)
				needsSourceUpdate = true
			default:
				// Neither changed (both match cache). This shouldn't happen since
				// we already checked srcHash == p4Hash above.
				panic("unreachable")
			}

		case !hasSrc && !hasP4:
			// Both deleted (was only in cache). Nothing to do.
		}
	}

	// Check if on-disk P4 patches need re-writing (e.g. to strip metadata).
	if !needsP4Update && len(patches) == nP4 {
		for i, m := range patches {
			sanitized := stripPatchMetadata(m.content)
			if i < len(p4Patches) && strings.ReplaceAll(p4Patches[i].content, "\r\n", "\n") != sanitized {
				needsP4Update = true
				break
			}
		}
	}

	return b.applyAndCachePatches(sourceDir, patchDirPath, llvmVersion, patches, cachePath, needsSourceUpdate, needsP4Update)
}

// applyAndCachePatches applies the patch series to source and/or P4, then
// updates the cache. This is the common tail of syncLLVMSource used by both
// the per-CL merge path and the early-return "one side empty" paths.
func (b *Builder) applyAndCachePatches(
	sourceDir, patchDirPath string,
	llvmVersion LLVMVersion,
	patches []patchFile,
	cachePath string,
	needsSourceUpdate, needsP4Update bool,
) error {
	if needsSourceUpdate {
		b.do("applying patches to source", func() error {
			if err := b.cleanToTag(sourceDir, llvmVersion.gitTag()); err != nil {
				return err
			}
			for i, m := range patches {
				// Write patch to temp file for git apply. The content is
				// sanitized on the way out so that git sees LF line endings
				// whatever the patch came from: P4 stores these files as type
				// text, so a Windows client syncs them back with CRLF endings
				// that the depot copy did not have, and git apply is far less
				// forgiving about a CRLF patch than about a CRLF working tree.
				tmpFile, err := os.CreateTemp("", "patch-*.patch")
				if err != nil {
					return fmt.Errorf("failed to create temp file: %w", err)
				}
				tmpPath := tmpFile.Name()
				defer os.Remove(tmpPath)

				if _, err := tmpFile.WriteString(stripPatchMetadata(m.content)); err != nil {
					tmpFile.Close()
					return fmt.Errorf("failed to write temp patch: %w", err)
				}
				tmpFile.Close()

				// Apply the diff.
				if _, err := b.invoke(b.tools.git, sourceDir, "apply", tmpPath); err != nil {
					return fmt.Errorf("failed to apply patch %d (%v):\n%w", i+1, m.name, err)
				}

				// Stage and commit with the subject/body from the patch.
				msg := extractCommitMessage(m.content)
				if _, err := b.invoke(b.tools.git, sourceDir, "add", "-A"); err != nil {
					return fmt.Errorf("failed to stage changes for patch %d:\n%w", i+1, err)
				}
				if _, err := b.invoke(b.tools.git, sourceDir, "commit", "-m", msg); err != nil {
					return fmt.Errorf("failed to commit patch %d (%v):\n%w", i+1, m.name, err)
				}
			}
			return nil
		})
	}

	if needsP4Update {
		b.do("exporting patches to P4 directory", func() error {
			// p4 edit existing files
			if isDir(patchDirPath) {
				b.p4Edit(patchDirPath)
			}
			// Remove old patch files
			if existingPatches, err := readPatchDir(patchDirPath); err == nil {
				for _, p := range existingPatches {
					os.Remove(p)
				}
			}
			// Create directory if needed
			if err := mkdir(patchDirPath); err != nil {
				return err
			}
			// Write patches with metadata stripped for P4
			for _, m := range patches {
				p := path.Join(patchDirPath, m.name)
				if err := os.WriteFile(p, []byte(stripPatchMetadata(m.content)), 0666); err != nil {
					return fmt.Errorf("failed to write patch '%v': %w", p, err)
				}
			}
			// Reconcile with P4
			if err := b.p4Reconcile(patchDirPath); err != nil {
				return err
			}
			// Revert any patch files that were opened for edit above but ended
			// up identical to the depot revision after we rewrote them.
			return b.p4RevertUnchanged(patchDirPath)
		})
	}

	// Update the per-patch cache.
	var cacheEntries []PatchCacheEntry
	for _, m := range patches {
		cacheEntries = append(cacheEntries, PatchCacheEntry{
			File: m.name,
			Hash: hashPatch(m.content),
		})
	}
	return savePatchCache(cachePath, cacheEntries)
}

// checks out the rpmalloc source
func (b *Builder) syncRpmallocSource() error {
	return b.do("syncing rpmalloc", func() error {
		return b.checkoutTag(b.paths.RpmallocSource, rpmallocGitRepo, rpmallocGitTag)
	})
}

// crossToolchainEnv returns the fallback environment that
// CrossCompileForLinuxToolchain.cmake reads when its -D definitions are absent.
//
// compiler-rt's libFuzzer configures a private libc++ as a nested
// ExternalProject. That child cmake inherits CMAKE_TOOLCHAIN_FILE but not the
// -D arguments, so the toolchain file would resolve the compiler to
// "/bin/clang.exe" and fail. It does inherit this environment.
//
// The build step needs it as well as the configure step, since ExternalProject
// does its configure work at build time.
func (b *Builder) crossToolchainEnv(llvmVersion LLVMVersion, triple string) map[string]string {
	// Values must match the -D arguments exactly, including the substDrive
	// rewrite that substedCmakeArgs applies. EPIC_CLANG_PROJECT_ROOT is the one
	// that actually differs: it feeds -ffile-prefix-map, so an unsubstituted
	// value here would stop matching the paths the nested build compiles under
	// and leak absolute paths into the private libc++ objects.
	realRoot := filepath.ToSlash(b.paths.ProjectRoot)
	nativeRoot := filepath.FromSlash(realRoot)
	subst := func(v string) string {
		v = strings.ReplaceAll(v, realRoot, b.substRoot())
		return strings.ReplaceAll(v, nativeRoot, b.substRoot())
	}
	return map[string]string{
		"EPIC_TOOLCHAIN_CAREFULLY_REDIST_DIR":    subst(b.sysrootDir(llvmVersion)),
		"EPIC_TOOLCHAIN_BOOTSTRAP_INSTALL_DIR":   subst(llvmVersion.bootstrapDir(b.paths)),
		"EPIC_TOOLCHAIN_EPIC_CLANG_ARCH":         triple,
		"EPIC_TOOLCHAIN_EPIC_CLANG_PROJECT_ROOT": subst(b.paths.ProjectRoot),
		"EPIC_TOOLCHAIN_EPIC_CLANG_SDK_ROOT":     subst(b.paths.UESdksRoot),
	}
}

// builds the compiler-rt for the given LLVM version and target
func (b *Builder) buildCompilerRT(llvmVersion LLVMVersion, target compilerRTTarget) error {
	sourceDir := path.Join(b.sourceDir(llvmVersion), "compiler-rt")
	buildDir := b.buildDir(llvmVersion, compilerRT, target.triple)
	installDir := b.installDir(llvmVersion, compilerRT, target.triple)

	if b.actions.Clean {
		b.do("cleaning", func() error {
			if err := os.RemoveAll(buildDir); err != nil {
				return err
			}
			if err := os.RemoveAll(installDir); err != nil {
				return err
			}
			return nil
		})
	}

	if !b.actions.GenPGO && !b.actions.Build {
		return nil
	}

	// The Windows and Linux runtimes are built by the bootstrap and linked by
	// lld. The Darwin runtimes are built by the Mac host compiler and linked by
	// Xcode's linker, so they take none of the lld settings.
	usesBootstrap := target.os != platform.Mac

	cmakeArgs := []string{
		"-S" + sourceDir,
		"-B" + buildDir,
		"-GNinja",
		"-DCMAKE_MAKE_PROGRAM=" + b.tools.ninja,
		`-DEPIC_CLANG_ARCH=` + target.triple,
		// The patched libFuzzer CMakeLists.txt compiles its out-of-tree sources
		// from ${EPIC_CLANG_DIR}/Source.
		`-DEPIC_CLANG_DIR=${EpicClang}`,
		`-DCMAKE_BUILD_TYPE:STRING=` + strings.ToUpper(b.cmakeBuildType),
	}
	if usesBootstrap {
		cmakeArgs = append(cmakeArgs,
			`-DLLVM_CONFIG_PATH=${Bootstrap}/bin/llvm-config.exe`,
			`-DSANITIZER_COMMON_LINK_FLAGS=-fuse-ld=lld`,
			`-DSCUDO_LINK_FLAGS=-fuse-ld=lld`,
		)
	}
	cmakeArgs = append(cmakeArgs,
		`-DCMAKE_INSTALL_PREFIX=`+installDir,
		`-DCMAKE_BUILD_WITH_INSTALL_RPATH=ON`,
		`-DCMAKE_CXX_STANDARD=17`, // Force C++17

		// Emit un-suffixed runtime names under lib/<triple> (per-target layout),
		// consistent with how the clang tool itself is built. This is what keeps
		// clang's auto-linked /DEFAULTLIB directives (e.g. clang_rt.profile.lib)
		// resolvable at link time.
		`-DLLVM_ENABLE_PER_TARGET_RUNTIME_DIR=ON`,
	)

	// Pin the install library directory that compiler-rt would otherwise
	// derive from LLVM_ENABLE_PER_TARGET_RUNTIME_DIR. base-config-ix.cmake
	// publishes COMPILER_RT_INSTALL_LIBRARY_DIR with set(... CACHE PATH ...),
	// which writes only when the entry is absent, so a build tree is fixed by
	// whatever the flag was on its first configure and no reconfigure can
	// change it. A tree holding the non-per-target value installs into
	// lib/<os>/<triple>, where deploy does not look. Passing it on the command
	// line overrides the cache and spares an existing tree from being wiped.
	//
	// compiler-rt ignores the per-target layout on Apple platforms and installs
	// into lib/darwin, which is also where the clang driver looks for them, so
	// the Darwin runtimes pin that instead.
	if target.os == platform.Mac {
		cmakeArgs = append(cmakeArgs, `-DCOMPILER_RT_INSTALL_LIBRARY_DIR:PATH=lib/darwin`)
	} else {
		cmakeArgs = append(cmakeArgs, `-DCOMPILER_RT_INSTALL_LIBRARY_DIR:PATH=lib`)
	}

	cmakeArgs = append(cmakeArgs,
		// Build all compiler-rt sanitizer libraries.
		"-DCOMPILER_RT_BUILD_SANITIZERS=ON",
		"-DCOMPILER_RT_SANITIZERS_TO_BUILD=all",

		// libFuzzer, XRay and ORC, so the toolchain carries
		// libclang_rt.fuzzer*.a, libclang_rt.xray*.a and liborc_rt.a.
		// LinuxTargetRules.bEnableLibFuzzer and -EnableLibFuzzer emit
		// -fsanitize=fuzzer, which fails at link without the fuzzer runtime.
		// XRay and ORC have no in-tree consumers, but a licensee passing
		// -fxray-instrument would not show up in a search.
		//
		// These reach the Perforce deploy as well as the bundle, since
		// copySharedResources copies <rtInstall>/lib/<triple> wholesale, adding
		// roughly ten .a files per target architecture to what is checked in.
		`-DCOMPILER_RT_BUILD_LIBFUZZER=ON`,
		`-DCOMPILER_RT_BUILD_XRAY=ON`,
		`-DCOMPILER_RT_BUILD_ORC=ON`,
	)

	// libFuzzer merges its private libc++ into the fuzzer runtimes with a
	// relocatable link that receives only the per-arch compile flags, so it
	// cannot otherwise be told which linker to use and falls back to
	// searching for the target's default one. There is no such linker on a
	// Windows host. See Patches/LLVM23/0010 for the cache variable this
	// feeds, which is empty upstream. Darwin builds libFuzzer without a
	// private libc++, so it has no such link.
	if usesBootstrap {
		cmakeArgs = append(cmakeArgs, `-DCOMPILER_RT_PARTIAL_LINK_FLAGS=-fuse-ld=lld`)
	}

	cmakeArgs = append(cmakeArgs,
		`-DLLVM_USE_RELATIVE_PATHS_IN_FILES=TRUE`,
		`-DLLVM_USE_RELATIVE_PATHS_IN_DEBUG_INFO=TRUE`,

		// Reproducible builds.
		`-DEPIC_CLANG_PROJECT_ROOT=`+b.paths.ProjectRoot,
		`-DEPIC_CLANG_SDK_ROOT=`+b.paths.UESdksRoot,
		`-DLLVM_APPEND_VC_REV=OFF`,

		// Pin Python so configure does not rely on one being on PATH.
		`-DPython3_EXECUTABLE=`+b.tools.python,
	)

	switch target.os {
	case platform.Mac:
		// Built by the Mac host compiler from the same LLVM release, which is
		// how upstream builds the Darwin runtimes. compiler-rt finds libtool
		// and lipo through xcrun.
		clangInstall := b.installDir(llvmVersion, clang, macArm64.String())
		cmakeArgs = append(cmakeArgs,
			`-DCMAKE_C_COMPILER=`+clangInstall+`/bin/clang`,
			`-DCMAKE_CXX_COMPILER=`+clangInstall+`/bin/clang++`,
			// Take LLVM's CMake package from the host compiler's install, and
			// keep Homebrew's prefixes out of every search, as the host build
			// does, so an LLVM installed there is never picked up instead.
			`-DLLVM_CMAKE_DIR=`+clangInstall,
			`-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local`,
			// The host compiler has no default sysroot, and CMake no longer
			// picks an SDK by itself, so name the macOS SDK for every compile,
			// including CMake's own compiler checks.
			`-DCMAKE_OSX_SYSROOT=macosx`,
			// Build macOS arm64 and x86_64 only, one slice for each macOS host.
			// Without these, compiler-rt also builds for x86_64h and arm64e, and
			// for every Apple OS whose SDK is installed.
			`-DDARWIN_osx_ARCHS=arm64;x86_64`,
			`-DDARWIN_osx_BUILTIN_ARCHS=arm64;x86_64`,
			`-DCOMPILER_RT_ENABLE_IOS=OFF`,
			`-DCOMPILER_RT_ENABLE_WATCHOS=OFF`,
			`-DCOMPILER_RT_ENABLE_TVOS=OFF`,
			`-DCOMPILER_RT_ENABLE_XROS=OFF`,
			// compiler-rt's standalone cmake does not include
			// HandleLLVMOptions.cmake, so the prefix map that strips the project
			// root from compiled output is passed directly.
			`-DCMAKE_C_FLAGS=-ffile-prefix-map=`+b.paths.ProjectRoot+`/=`,
			`-DCMAKE_CXX_FLAGS=-ffile-prefix-map=`+b.paths.ProjectRoot+`/=`,
			`-DCMAKE_ASM_FLAGS=-ffile-prefix-map=`+b.paths.ProjectRoot+`/=`,
		)
	case platform.Linux:
		cmakeArgs = append(cmakeArgs,
			`-DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON`,
			`-DCAREFULLY_REDIST_DIR=`+b.sysrootDir(llvmVersion),
			`-DBOOTSTRAP_INSTALL_DIR=${Bootstrap}`,
			`-DCMAKE_TOOLCHAIN_FILE=${CMakeFiles}/CrossCompileForLinuxToolchain.cmake`,
			`-DLLVM_ENABLE_ZLIB=FORCE_ON`,
			`-DZLIB_LIBRARY=${ZLib}/lib/Unix/`+target.triple+`/libz.a`,
			`-DZLIB_INCLUDE_DIR=${ZLib}/include`,
		)
	case platform.Windows:
		// Reproducible builds: strip absolute paths from compiled objects and
		// debug info. compiler-rt's standalone cmake does not include
		// HandleLLVMOptions.cmake, so the EPIC_CLANG_PROJECT_ROOT /
		// EPIC_CLANG_SDK_ROOT variables are not processed. We need to add the
		// prefix-map flags directly. Both forward-slash and backslash variants
		// are needed because __FILE__ on Windows uses backslashes.
		nativeProjectRoot := strings.ReplaceAll(b.paths.ProjectRoot, "/", `\`)
		nativeSdkRoot := strings.ReplaceAll(b.paths.UESdksRoot, "/", `\`)
		// Note: -ffile-prefix-map is a driver-only flag in clang 18 and cannot
		// be passed via -Xclang. Use the individual cc1 flags instead.
		reproducibleFlags := `` +
			// /Brepro on the compiler causes clang-cl to emit a content-hash
			// (rather than wall-clock) TimeDateStamp in each .obj's COFF header,
			// which is then preserved when the archiver bundles them into .lib.
			` /Brepro` +
			// Force the compilation directory embedded in CodeView/DWARF debug
			// info (and coverage mapping) to a literal ".", instead of the
			// absolute cwd. Without this, each .obj records its absolute build
			// path, defeating reproducibility even when prefix-map is set.
			` -ffile-compilation-dir=.` +
			` -Xclang -fmacro-prefix-map=` + b.paths.ProjectRoot + `/=` +
			` -Xclang -fmacro-prefix-map=` + nativeProjectRoot + `\=` +
			` -Xclang -fdebug-prefix-map=` + b.paths.ProjectRoot + `/=` +
			` -Xclang -fdebug-prefix-map=` + nativeProjectRoot + `\=` +
			` -Xclang -fmacro-prefix-map=` + b.paths.UESdksRoot + `/=sdk/` +
			` -Xclang -fmacro-prefix-map=` + nativeSdkRoot + `\=sdk/` +
			` -Xclang -fdebug-prefix-map=` + b.paths.UESdksRoot + `/=sdk/` +
			` -Xclang -fdebug-prefix-map=` + nativeSdkRoot + `\=sdk/`

		// Suppress the per-.obj S_ENVBLOCK CodeView record that otherwise
		// embeds the full clang invocation (including absolute -I and
		// -resource-dir paths) into every object. Those paths leak the project
		// root verbatim, and -fdebug-prefix-map does not rewrite them because
		// they are flag values rather than file references.
		codeViewFlags := ` -gno-codeview-command-line`

		sysIncludeFlags := `/X`
		for _, inc := range b.windowsSystemIncludes() {
			sysIncludeFlags += ` /imsvc "` + inc + `"`
		}
		cFlags := sysIncludeFlags + reproducibleFlags + codeViewFlags
		cxxFlags := sysIncludeFlags + reproducibleFlags + codeViewFlags
		asmFlags := reproducibleFlags

		linkerFlags := windowsLinkerFlags

		cmakeArgs = append(cmakeArgs,
			`-DCMAKE_C_COMPILER=${Bootstrap}/bin/clang-cl.exe`,
			`-DCMAKE_CXX_COMPILER=${Bootstrap}/bin/clang-cl.exe`,
			`-DCMAKE_LINKER=${Bootstrap}/bin/lld-link.exe`,
			`-DCMAKE_AR=${Bootstrap}/bin/llvm-lib.exe`,
			`-DCMAKE_MT=${Bootstrap}/bin/llvm-mt.exe`,
			`-DCMAKE_RC_COMPILER=${Bootstrap}/bin/llvm-rc.exe`,
			// The bootstrap MASM assembler is x64-only; it is only used for the x64
			// target's .asm files (arm64 compiler-rt uses .S handled by the C
			// compiler).
			`-DCMAKE_ASM_MASM_COMPILER=${Bootstrap}/bin/llvm-ml.exe`,
			asmSimulateIDMSVC,
			`-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`,
			`-DCMAKE_C_FLAGS=`+cFlags,
			`-DCMAKE_CXX_FLAGS=`+cxxFlags,
			`-DCMAKE_ASM_FLAGS=`+asmFlags,
		)

		switch target.arch {
		case platform.Arm64:
			// Build the arm64 Windows runtimes from the x64 bootstrap. The arm64
			// import libraries are only required here, so validate them at point of
			// use rather than gating every build on their presence.
			arm64LibPaths, err := b.arm64WindowsLibPaths("the " + tripleWinArm64 + " runtimes")
			if err != nil {
				return err
			}
			linkerFlags += arm64LibPaths
			// Emit arm64 code by setting only the per-language compiler target. We
			// deliberately do NOT use a CMake toolchain file / CMAKE_SYSTEM_NAME
			// here: that would put CMake into cross-compile mode and flip
			// compiler-rt's link-library probes (libdl/librt/libm/libpthread/...)
			// so they no longer link during detection and are wrongly reported as
			// present on Windows, dragging Unix sanitizer libs into the link. As a
			// same-OS (Windows host -> Windows arm64) build, keeping the native
			// configuration makes those probes behave exactly as for the x64
			// runtime, while clang-cl still emits aarch64 objects.
			cmakeArgs = append(cmakeArgs,
				`-DCMAKE_C_COMPILER_TARGET=`+tripleWinArm64,
				`-DCMAKE_CXX_COMPILER_TARGET=`+tripleWinArm64,
				`-DCMAKE_ASM_COMPILER_TARGET=`+tripleWinArm64,
				`-DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON`,
			)
		case platform.X64:
			// Native x64 target. Pass the x64 import-library paths explicitly.
			x64LibPaths := b.x64WindowsLibPaths()
			linkerFlags += x64LibPaths
			// Pin the per-target runtime directory name. This is the only target
			// that does not set COMPILER_RT_DEFAULT_TARGET_ONLY, so compiler-rt
			// would otherwise take COMPILER_RT_DEFAULT_TARGET_TRIPLE from whatever
			// LLVMConfig.cmake find_package resolves. The bootstrap redist ships
			// neither llvm-config.exe nor LLVMConfig.cmake, so a console SDK on
			// PATH can win and the runtimes install to lib/<foreign-triple>, which
			// copySharedResources then fails to find. This cannot be combined with
			// COMPILER_RT_DEFAULT_TARGET_ONLY: compiler-rt errors if both are set.
			cmakeArgs = append(cmakeArgs,
				`-DCMAKE_ASM_MASM_FLAGS=-m64`,
				`-DCOMPILER_RT_DEFAULT_TARGET_TRIPLE=`+tripleWinX64,
			)
		default:
			panic(fmt.Sprintf("no Windows compiler-rt configuration for architecture %q", target.arch))
		}

		cmakeArgs = append(cmakeArgs,
			`-DCMAKE_EXE_LINKER_FLAGS=`+linkerFlags,
			`-DCMAKE_SHARED_LINKER_FLAGS=`+linkerFlags,
		)
	default:
		panic(fmt.Sprintf("no compiler-rt configuration for target operating system %q", target.os))
	}

	// Apply string expansions to all the arguments, then route every
	// project-root-relative path through substDrive so cmake's source-tree
	// analysis produces drive-independent .obj output paths.
	cmakeArgs, err := expandList(cmakeArgs, llvmVersion.pathReplacements(b.paths))
	if err != nil {
		return err
	}
	cmakeArgs = b.substedCmakeArgs(cmakeArgs)

	// Reconfigure cmake if the hash of the arguments does not match the cached
	// hash.
	toolchainEnv := b.crossToolchainEnv(llvmVersion, target.triple)

	reconfigureCmake := func() error {
		return b.do("configuring cmake", func() error {
			_, err := b.invokeWithEnv(b.tools.cmake, sourceDir, toolchainEnv, cmakeArgs...)
			return err
		})
	}

	cmakeArgHash := hash(strings.Join(cmakeArgs, "|^|"))
	cachedArgHashPath := path.Join(buildDir, "cmake-arg-hash.txt")
	if err := b.runIfHashDiffers(cmakeArgHash, cachedArgHashPath, reconfigureCmake); err != nil {
		return err
	}

	if b.actions.Build {
		// A Linux target builds libFuzzer's private libc++ as a nested CMake
		// project, whose configure step fails when it runs under UbaNinja. The
		// runtimes are small, so a Linux target builds with local ninja.
		ninja := b.buildNinja()
		if target.os == platform.Linux {
			ninja = b.tools.ninja
		}
		b.do("building", func() error {
			_, err := b.invokeWithEnv(ninja, buildDir, toolchainEnv, "all")
			return err
		})
		b.do("installing", func() error {
			_, err := b.invoke(b.tools.cmake, buildDir, "-P", "cmake_install.cmake")
			return err
		})
	}
	return nil
}

// builds libc++ and libc++abi for the given LLVM version and Linux target.
// libc++ is a target artifact: it is built once with the Windows x64 bootstrap
// regardless of which host compilers are produced, exactly like compiler-rt.
func (b *Builder) buildLibCxx(llvmVersion LLVMVersion, target compilerRTTarget) error {
	sourceDir := path.Join(b.sourceDir(llvmVersion), "runtimes")
	buildDir := b.buildDir(llvmVersion, libCxx, target.triple)
	installDir := b.installDir(llvmVersion, libCxx, target.triple)

	if b.actions.Clean {
		b.do("cleaning", func() error {
			if err := os.RemoveAll(buildDir); err != nil {
				return err
			}
			return os.RemoveAll(installDir)
		})
	}

	if !b.actions.Build {
		return nil
	}

	cmakeArgs := []string{
		"-S" + sourceDir,
		"-B" + buildDir,
		"-GNinja",
		"-DCMAKE_MAKE_PROGRAM=" + b.tools.ninja,
		`-DCMAKE_BUILD_TYPE:STRING=` + strings.ToUpper(b.cmakeBuildType),
		`-DEPIC_CLANG_ARCH=` + target.triple,
		`-DCAREFULLY_REDIST_DIR=` + b.sysrootDir(llvmVersion),
		`-DBOOTSTRAP_INSTALL_DIR=${Bootstrap}`,
		`-DCMAKE_TOOLCHAIN_FILE=${CMakeFiles}/CrossCompileForLinuxToolchain.cmake`,
		`-DCMAKE_INSTALL_PREFIX=` + installDir,
		`-DPython3_EXECUTABLE=` + b.tools.python,

		// Static only, and without LLVM's unwinder, which is the shape the
		// toolchain ships.
		`-DLLVM_ENABLE_RUNTIMES=libcxx;libcxxabi`,
		`-DLIBCXXABI_USE_LLVM_UNWINDER=OFF`,
		`-DLIBCXX_ENABLE_SHARED=OFF`,
		`-DLIBCXXABI_ENABLE_SHARED=OFF`,

		// These static archives are linked into the engine's .so modules, so
		// every object has to be position independent. The vanilla toolchain
		// got this for free by building the runtimes as part of a full LLVM
		// build, where LLVM_ENABLE_PIC=ON propagates down; configuring the
		// runtimes standalone inherits nothing. Without it the archive cannot
		// link into any shared library: "relocation R_X86_64_PC32 cannot be
		// used against symbol __cxa_terminate_handler; recompile with -fPIC",
		// plus "R_X86_64_TPOFF32 ... cannot be used with -shared" from the
		// local-exec TLS model that non-PIC compilation selects.
		`-DCMAKE_POSITION_INDEPENDENT_CODE=ON`,

		// Reproducible builds, matching the other targets.
		`-DLLVM_USE_RELATIVE_PATHS_IN_FILES=TRUE`,
		`-DLLVM_USE_RELATIVE_PATHS_IN_DEBUG_INFO=TRUE`,
		`-DEPIC_CLANG_PROJECT_ROOT=` + b.paths.ProjectRoot,
		`-DEPIC_CLANG_SDK_ROOT=` + b.paths.UESdksRoot,
		`-DLLVM_APPEND_VC_REV=OFF`,

		// Pin Python so configure does not rely on one being on PATH.
		`-DPython3_EXECUTABLE=` + b.tools.python,
	}

	cmakeArgs, err := expandList(cmakeArgs, llvmVersion.pathReplacements(b.paths))
	if err != nil {
		return err
	}
	cmakeArgs = b.substedCmakeArgs(cmakeArgs)

	// Same fallback environment the compiler-rt build exports, for the same
	// reason: a child CMake process that re-reads the toolchain file without our
	// -D arguments can still recover them. The toolchain file's
	// CMAKE_TRY_COMPILE_PLATFORM_VARIABLES covers try_compile specifically; this
	// covers the general case, and costs nothing when the -D arguments are there.
	toolchainEnv := b.crossToolchainEnv(llvmVersion, target.triple)

	reconfigureCmake := func() error {
		return b.do("configuring cmake", func() error {
			_, err := b.invokeWithEnv(b.tools.cmake, sourceDir, toolchainEnv, cmakeArgs...)
			return err
		})
	}

	cmakeArgHash := hash(strings.Join(cmakeArgs, "|^|"))
	cachedArgHashPath := path.Join(buildDir, "cmake-arg-hash.txt")
	if err := b.runIfHashDiffers(cmakeArgHash, cachedArgHashPath, reconfigureCmake); err != nil {
		return err
	}

	// Build and install are split, matching buildCompilerRT. The `all` target
	// goes through buildNinja() so it is distributed via UbaNinja when -uba is
	// set, while the install step always runs locally through cmake. This
	// function needs no b.actions.Build guard, because it has already returned
	// early if Build is not set. buildCompilerRT needs one because it must also
	// admit GenPGO.
	b.do("building", func() error {
		_, err := b.invokeWithEnv(b.buildNinja(), buildDir, toolchainEnv, "all")
		return err
	})
	return b.do("installing", func() error {
		_, err := b.invoke(b.tools.cmake, buildDir, "-P", "cmake_install.cmake")
		return err
	})
}

type ClangBuildConfig struct {
	Version           LLVMVersion
	Host              HostType
	IsPGOInstrumented bool
	PGOTarget         string
}

// flavor is the intermediate-directory segment that separates one clang build
// from another, e.g. "windows-x64", "windows-arm64", "linux-x64" or the
// PGO-instrumented "windows-x64-pgo". This is what keeps the per-host (and per
// host-architecture) build/install/test trees apart.
func (c ClangBuildConfig) flavor() string {
	parts := []string{c.Host.String()}
	if c.IsPGOInstrumented {
		parts = append(parts, "pgo")
	}
	return strings.Join(parts, "-")
}

func (b *Builder) windowsSystemIncludes() []string {
	return []string{
		b.paths.VSInclude,
		b.paths.WindowsKitInclude + `/ucrt`,
		b.paths.WindowsKitInclude + `/shared`,
		b.paths.WindowsKitInclude + `/um`,
		b.paths.WindowsKitInclude + `/winrt`,
	}
}

// x64WindowsLibPaths returns the lld-link /libpath: flags for the native x64
// Windows CRT and SDK import libraries. These paths are required for every
// build and validated up-front in run(), so no point-of-use check is needed.
func (b *Builder) x64WindowsLibPaths() string {
	return fmt.Sprintf(` /libpath:"%v" /libpath:"%v" /libpath:"%v"`,
		b.paths.VSLibX64, b.paths.WindowsKitLibUcrtX64, b.paths.WindowsKitLibUmX64)
}

// arm64WindowsLibPaths validates that the arm64 Windows import libraries are
// present and returns the lld-link /libpath: flags that add them to the link.
// These libraries are only needed when cross-building an arm64 Windows artifact,
// so they are validated here at point of use rather than for every build. what
// names the step requiring them, for the error message.
func (b *Builder) arm64WindowsLibPaths(what string) (string, error) {
	for _, p := range []struct{ name, dir string }{
		{"VSLibArm64", b.paths.VSLibArm64},
		{"WindowsKitLibUcrtArm64", b.paths.WindowsKitLibUcrtArm64},
		{"WindowsKitLibUmArm64", b.paths.WindowsKitLibUmArm64},
	} {
		if !isDir(p.dir) {
			return "", fmt.Errorf("%v not found at '%v' (required to build %v)", p.name, p.dir, what)
		}
	}
	return fmt.Sprintf(` /libpath:"%v" /libpath:"%v" /libpath:"%v"`,
		b.paths.VSLibArm64, b.paths.WindowsKitLibUcrtArm64, b.paths.WindowsKitLibUmArm64), nil
}

// linuxHostTriple maps a host architecture to the Linux target triple used both
// as the compiler target and as the sysroot / zlib subdirectory name.
func linuxHostTriple(arch platform.Arch) string {
	switch arch {
	case platform.X64:
		return tripleLinuxX64
	case platform.Arm64:
		return tripleLinuxArm64
	default:
		panic(fmt.Sprintf("no Linux triple for architecture %q", arch))
	}
}

// builds clang for the given clang configuration
func (b *Builder) buildClang(cfg ClangBuildConfig) error {
	flavor := cfg.flavor()
	sourceDir := path.Join(b.sourceDir(cfg.Version), "llvm")
	buildDir := b.buildDir(cfg.Version, clang, flavor)
	installDir := b.installDir(cfg.Version, clang, flavor)
	testDir := b.testDir(cfg.Version, clang, flavor)
	cmakeBuildType := strings.ToUpper(b.cmakeBuildType)

	if b.actions.Clean {
		b.do("cleaning", func() error {
			if err := os.RemoveAll(buildDir); err != nil {
				return err
			}
			if err := os.RemoveAll(installDir); err != nil {
				return err
			}
			if err := os.RemoveAll(testDir); err != nil {
				return err
			}
			return nil
		})
	}

	if !b.actions.GenPGO && !b.actions.Build {
		return nil
	}

	projectsToBuild := []string{"clang", "lld"}
	if !cfg.IsPGOInstrumented {
		projectsToBuild = append(projectsToBuild, "clang-tools-extra")
	}

	cmakeArgs := []string{
		"-S" + sourceDir,
		"-B" + buildDir,
		"-GNinja",
		"-DCMAKE_MAKE_PROGRAM=" + b.tools.ninja,
		`-DCMAKE_BUILD_TYPE:STRING=` + cmakeBuildType,
		`-DCMAKE_CXX_STANDARD=17`,
		`-DCMAKE_PROJECT_LLVM_INCLUDE=${CMakeFiles}/InjectIncludeDirectories.cmake`,
		`-DLLVM_ENABLE_PROJECTS=` + strings.Join(projectsToBuild, ";"),
		`-DLLVM_TARGETS_TO_BUILD=AArch64;X86`,
		`-DEPIC_CLANG_DIR=${EpicClang}`,
		`-DCMAKE_INSTALL_PREFIX=` + installDir,

		// We need to force disable assertions because the static analyzer has bugs
		// in Epic code that are only caught by assertions!
		`-DLLVM_ENABLE_ASSERTIONS=OFF`,

		// Treat warnings as errors
		"-DLLVM_ENABLE_WERROR=ON",

		// Nothing here builds or ships the LLVM microbenchmarks, and their
		// vendored google-benchmark copy does not compile under the warning set
		// LLVM_ENABLE_WERROR above turns fatal: as of LLVM 22 its sysinfo.cc has a
		// default label on a switch that covers every PROCESSOR_CACHE_TYPE
		// enumerator, which -Wcovered-switch-default rejects. The option defaults
		// to ON upstream, so it has to be turned off explicitly.
		`-DLLVM_INCLUDE_BENCHMARKS=OFF`,

		`-DLLVM_USE_RELATIVE_PATHS_IN_FILES=TRUE`,
		`-DLLVM_USE_RELATIVE_PATHS_IN_DEBUG_INFO=TRUE`,
		`-DLLVM_ENABLE_DIA_SDK=OFF`,

		// Reproducible builds: strip project root and SDK root from all embedded
		// paths, and disable VCS revision embedding to avoid llvm-repo path leaks.
		`-DEPIC_CLANG_PROJECT_ROOT=` + b.paths.ProjectRoot,
		`-DEPIC_CLANG_SDK_ROOT=` + b.paths.UESdksRoot,
		`-DLLVM_APPEND_VC_REV=OFF`,

		// Pin Python so configure does not rely on one being on PATH.
		`-DPython3_EXECUTABLE=` + b.tools.python,
	}
	if cfg.Version.major >= 23 {
		// LLVM's shared PCH lacks the per-target LLVM_BUILD_STATIC and
		// CLANG_BUILD_STATIC definitions, so clang-cl rejects its reuse.
		cmakeArgs = append(cmakeArgs, `-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON`)
	}
	// Cross builds (Linux, Windows arm64 and macOS x64) consume the native LLVM
	// build tools (tblgen, etc.) from the native host's clang build.
	nativeToolDir := b.buildDir(cfg.Version, clang, nativeHost.String()) + "/bin"

	switch cfg.Host.os {
	case platform.Linux:
		arch := linuxHostTriple(cfg.Host.arch)
		cmakeArgs = append(cmakeArgs,
			`-DCAREFULLY_REDIST_DIR=`+b.sysrootDir(cfg.Version),
			`-DBOOTSTRAP_INSTALL_DIR=${Bootstrap}`,
			`-DEPIC_CLANG_ARCH=`+arch,
			`-DLLVM_NATIVE_TOOL_DIR=`+nativeToolDir,
			`-DLLVM_CONFIG_PATH=${Bootstrap}/bin/llvm-config.exe`,
			`-DCMAKE_TOOLCHAIN_FILE=${CMakeFiles}/CrossCompileForLinuxToolchain.cmake`,
			`-DLLVM_ENABLE_LIBCXX=OFF`,
			`-DLLVM_INCLUDE_TESTS=OFF`,
			`-DLLVM_HOST_TRIPLE=`+arch,
			`-DCMAKE_POSITION_INDEPENDENT_CODE=ON`,

			// We need to build against zlib for debug info compression.
			`-DLLVM_ENABLE_ZLIB=FORCE_ON`,
			`-DZLIB_LIBRARY:PATH=${ZLib}/lib/Unix/`+arch+`/Release/libz.a`,
			`-DZLIB_INCLUDE_DIR:PATH=${ZLib}/include`,
			`-DHAVE_ZLIB=1`,
		)
	case platform.Windows:
		// The compiler binaries are built with the x64 bootstrap
		// clang-cl for both the native x64 host and the cross-built arm64 host;
		// the differences are the target triple (set by the arm64 toolchain
		// file), the import-library search paths, and the zlib flavor.

		// Reproducibility flags applied to both C and C++ compilation:
		//   /Brepro                       - content-hash TimeDateStamp in each
		//                                   .obj (preserved in .lib archives).
		//   -ffile-compilation-dir=.      - embed "." instead of the absolute
		//                                   cwd in CodeView/DWARF debug info,
		//                                   so the build path is not baked
		//                                   into outputs.
		//   -gno-codeview-command-line    - suppress the S_ENVBLOCK record
		//                                   that otherwise embeds the full
		//                                   clang invocation (with absolute
		//                                   -I/-resource-dir paths) into each
		//                                   .obj.
		reproFlags := `/Brepro -ffile-compilation-dir=. -gno-codeview-command-line`

		// /X ignores ambient INCLUDE; /imsvc pins the SDK headers. Both C and C++
		// need it so C sources find system headers on clean agents.
		sysIncludeFlags := ` /X`
		for _, inc := range b.windowsSystemIncludes() {
			sysIncludeFlags += ` /imsvc "` + inc + `"`
		}
		cFlags := reproFlags + sysIncludeFlags
		cxxFlags := reproFlags + sysIncludeFlags
		cxxFlags += " -Wno-microsoft-unqualified-friend"
		cxxFlags += " -Wno-microsoft-template"

		// When consuming PGO data, suppress the per-function hash-mismatch
		// warning. It fires for every function whose IR hash does not match the
		// profile, which covers the utility tools such as FileCheck and any code
		// the profiling workload does not exercise. LLVM_ENABLE_WERROR=ON would
		// otherwise turn each one into a build-breaking error.
		// -no-pgo-warn-mismatch targets this specific case, and the
		// "unknown function" warning is already off by default (PGOWarnMissing).
		if cfg.PGOTarget != "" && isFile(cfg.PGOTarget) {
			cFlags += " -mllvm -no-pgo-warn-mismatch"
			cxxFlags += " -mllvm -no-pgo-warn-mismatch"
		}

		linkerFlags := windowsLinkerFlags

		cmakeArgs = append(cmakeArgs,
			`-DCMAKE_C_COMPILER=${Bootstrap}/bin/clang-cl.exe`,
			`-DCMAKE_CXX_COMPILER=${Bootstrap}/bin/clang-cl.exe`,
			`-DCMAKE_LINKER=${Bootstrap}/bin/lld-link.exe`,
			`-DCMAKE_AR=${Bootstrap}/bin/llvm-lib.exe`,
			`-DCMAKE_MT=${Bootstrap}/bin/llvm-mt.exe`,
			`-DCMAKE_RC_COMPILER=${Bootstrap}/bin/llvm-rc.exe`,
			// The bootstrap MASM assembler is x64-only, but assembly files are
			// disabled below, so it is never invoked for either host.
			`-DCMAKE_ASM_MASM_COMPILER=${Bootstrap}/bin/llvm-ml.exe`,
			asmSimulateIDMSVC,
			`-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`,

			// enable generating debuginfo from RELEASE
			`-DLLVM_ENABLE_PDB=ON`,

			// Always statically link the CRT on Windows.
			`-DLLVM_USE_CRT_`+cmakeBuildType+`=MT`,

			// We need to build against zlib for debug info compression.
			`-DLLVM_ENABLE_ZLIB=FORCE_ON`,
			`-DZLIB_INCLUDE_DIR:PATH=${ZLib}/include`,
			`-DHAVE_ZLIB=1`,

			// Compiler crashes in BLAKE3 assembly code
			// See: https://github.com/llvm/llvm-project/issues/91041
			`-DLLVM_DISABLE_ASSEMBLY_FILES=1`,
		)

		switch cfg.Host.arch {
		case platform.Arm64:
			// Cross-build an arm64 Windows compiler from the x64 bootstrap. The
			// arm64 import libraries live under the Carefully-Redist SDK and are
			// only required for this host, so validate them here rather than
			// forcing every invocation to have them present.
			arm64LibPaths, err := b.arm64WindowsLibPaths("the Windows arm64 host toolchain")
			if err != nil {
				return err
			}
			linkerFlags += arm64LibPaths

			cmakeArgs = append(cmakeArgs,
				// The toolchain file sets CMAKE_SYSTEM_NAME/PROCESSOR, the
				// aarch64-pc-windows-msvc compiler target and the find-root
				// modes; it deliberately does not touch CMAKE_*_FLAGS, which are
				// supplied above so the reproducibility flags are shared with the
				// native build.
				`-DCMAKE_TOOLCHAIN_FILE=${CMakeFiles}/CrossCompileForWindowsArm64Toolchain.cmake`,
				`-DLLVM_HOST_TRIPLE=`+tripleWinArm64,
				`-DLLVM_NATIVE_TOOL_DIR=`+nativeToolDir,
				`-DLLVM_CONFIG_PATH=${Bootstrap}/bin/llvm-config.exe`,
				// The cross-built tests cannot run on the x64 build machine.
				`-DLLVM_INCLUDE_TESTS=OFF`,
				`-DZLIB_LIBRARY:PATH=${ZLib}/lib/Win64/arm64/Release/zlibstatic.lib`,
			)
		case platform.X64:
			// Native x64 host. Pass the x64 import-library paths explicitly.
			x64LibPaths := b.x64WindowsLibPaths()
			linkerFlags += x64LibPaths
			cmakeArgs = append(cmakeArgs,
				`-DCMAKE_ASM_MASM_FLAGS=-m64`,
				`-DZLIB_LIBRARY:PATH=${ZLib}/lib/Win64/Release/zlibstatic.lib`,
			)
		default:
			panic(fmt.Sprintf("no Windows host configuration for architecture %q", cfg.Host.arch))
		}

		cmakeArgs = append(cmakeArgs,
			`-DCMAKE_C_FLAGS=`+cFlags,
			`-DCMAKE_CXX_FLAGS=`+cxxFlags,
			`-DCMAKE_EXE_LINKER_FLAGS=`+linkerFlags,
			`-DCMAKE_SHARED_LINKER_FLAGS=`+linkerFlags,
		)
	case platform.Mac:
		// Built by Xcode's compiler, which cmake finds through the DEVELOPER_DIR
		// or xcode-select setting, against the macOS SDK. Xcode's linker gives
		// every arm64 binary the ad-hoc signature macOS needs to run it.
		switch cfg.Host.arch {
		case platform.Arm64:
			cmakeArgs = append(cmakeArgs, `-DCMAKE_OSX_ARCHITECTURES=arm64`)
		case platform.X64:
			// Cross-built on the arm64 Mac. LLVM would otherwise take the host
			// triple, and so the default target, from the build machine.
			cmakeArgs = append(cmakeArgs,
				`-DCMAKE_OSX_ARCHITECTURES=x86_64`,
				`-DLLVM_HOST_TRIPLE=x86_64-apple-darwin`,
				`-DLLVM_NATIVE_TOOL_DIR=`+nativeToolDir,
			)
		default:
			panic(fmt.Sprintf("no macOS host configuration for architecture %q", cfg.Host.arch))
		}
		cmakeArgs = append(cmakeArgs,
			`-DCMAKE_OSX_DEPLOYMENT_TARGET=`+macDeploymentTarget,

			// We need to build against zlib for debug info compression. The
			// macOS SDK provides it, and every macOS release has the library.
			`-DLLVM_ENABLE_ZLIB=FORCE_ON`,

			// The deployed binaries must depend on nothing outside macOS, but
			// LLVM links optional libraries whenever configure finds them, and a
			// build machine may have Homebrew copies. Keep configure out of the
			// Homebrew prefixes, and turn off the optional libraries the other
			// hosts do not use.
			`-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local`,
			`-DLLVM_ENABLE_ZSTD=OFF`,
			`-DLLVM_ENABLE_LIBXML2=OFF`,
			`-DLLVM_ENABLE_LIBEDIT=OFF`,
		)
	default:
		panic(fmt.Sprintf("no clang configuration for host operating system %q", cfg.Host.os))
	}

	if cfg.IsPGOInstrumented {
		cmakeArgs = append(cmakeArgs,
			"-DLLVM_BUILD_INSTRUMENTED=IR",
			"-DLLVM_BUILD_RUNTIME=OFF",
		)
	}

	if cfg.PGOTarget != "" {
		if isFile(cfg.PGOTarget) {
			cmakeArgs = append(cmakeArgs, "-DLLVM_PROFDATA_FILE="+cfg.PGOTarget)
		} else {
			b.log("profdata file not found at '%v'. Building without PGO", cfg.PGOTarget)
		}
	}

	// The integrated rpmalloc CRT allocator is a Windows compiler-performance
	// optimization. It is enabled for the native x64 host only; the arm64 host
	// can adopt it once the cross build is validated with rpmalloc for arm64.
	if !cfg.IsPGOInstrumented && cfg.Host == windowsX64 && b.cmakeBuildType != "debug" {
		cmakeArgs = append(cmakeArgs, "-DLLVM_INTEGRATED_CRT_ALLOC=${RpmallocSource}")
	} else {
		cmakeArgs = append(cmakeArgs, "-ULLVM_INTEGRATED_CRT_ALLOC")
	}

	// Register that our Clang is different from other Clang's.
	ClangVendor := "Epic Games, Inc."
	if cfg.IsPGOInstrumented {
		ClangVendor = ClangVendor + " INSTRUMENTED DO NOT SHIP"
	}
	cmakeArgs = append(cmakeArgs, `-DCLANG_VENDOR=`+ClangVendor)

	// Stamp the build with a deterministic id that changes whenever our fork changes (the upstream LLVM
	// tag, the patch set, the CMake configuration or the Epic source overlays). It is forced into the
	// version-control revision, which GenerateVersionFromVCS.cmake writes into VCSVersion.inc. That header
	// is included only by clang's Version.cpp, so changing the id recompiles just that one file. The id
	// therefore becomes part of getClangFullRepositoryVersion(), which:
	//   - is shown in "clang --version" (as the "(EpicClang <id>)" repository suffix),
	//   - is embedded in every PCH/AST file and validated on load, so a PCH produced by a different
	//     EpicClang build (or a different Clang variant) is rejected with a hard error
	//     (err_ast_file_different_branch) instead of being read as subtly-wrong data, and
	//   - is written to the deployed build version file, letting UnrealBuildTool key its caches on the
	//     exact compiler build even when the upstream Clang version is unchanged.
	// The revision is a content hash, not a timestamp or real VC revision, so builds stay reproducible.
	buildId, buildIdErr := b.computeBuildId(cfg.Version)
	if buildIdErr != nil {
		return buildIdErr
	}
	cmakeArgs = append(cmakeArgs,
		`-DLLVM_FORCE_VC_REVISION=`+buildId,
		`-DLLVM_FORCE_VC_REPOSITORY=EpicClang`,
	)

	// Apply string expansions to all the arguments, then route every
	// project-root-relative path through substDrive so cmake's source-tree
	// analysis produces drive-independent .obj output paths.
	cmakeArgs, err := expandList(cmakeArgs, cfg.Version.pathReplacements(b.paths))
	if err != nil {
		return err
	}
	cmakeArgs = b.substedCmakeArgs(cmakeArgs)

	// Reconfigure cmake if the hash of the arguments does not match the cached
	// hash.
	reconfigureCmake := func() error {
		return b.do("configuring cmake", func() error {
			_, err := b.invoke(b.tools.cmake, sourceDir, cmakeArgs...)
			return err
		})
	}

	cmakeArgHash := hash(strings.Join(cmakeArgs, "|^|"))
	cachedArgHashPath := path.Join(buildDir, "cmake-arg-hash.txt")
	if err := b.runIfHashDiffers(cmakeArgHash, cachedArgHashPath, reconfigureCmake); err != nil {
		return err
	}

	if (b.actions.GenPGO && cfg.IsPGOInstrumented) ||
		(b.actions.Build && !cfg.IsPGOInstrumented) {
		b.do("building", func() error {
			_, err := b.invoke(b.buildNinja(), buildDir, "all")
			return err
		})
		b.do("installing", func() error {
			_, err := b.invoke(b.tools.cmake, buildDir, "-P", "cmake_install.cmake")
			return err
		})
	}

	if cfg.Host == nativeHost {
		// Copy the compile_commands.json from the native build directory to the
		// source directory so that clangd (editing the LLVM source) can do its
		// thing. Only the native build's commands are useful here.
		src := path.Join(buildDir, "compile_commands.json")
		dst := path.Join(b.sourceDir(cfg.Version), "compile_commands.json")
		if err := copyFile(dst, src); err != nil {
			return err
		}
	}

	return nil
}

// Temporarily copies the PGO instrumented build to the deploy directory, builds
// a number of UBA targets, collects the profraw files and merges them into the
// cfg.Version.profdata file.
func (b *Builder) generatePGOProfdata(cfg ClangBuildConfig) error {
	profdata := filepath.Join(b.paths.ProfDataDir, cfg.Version.profdata)

	for _, deployDir := range []string{b.paths.WindowsDeployDir, b.paths.LinuxDeployDir} {
		// Rename the deploy directory so we can run UBT with the profiled version
		deployBackupDir := deployDir + "-bkp"
		if isDir(deployBackupDir) && os.RemoveAll(deployBackupDir) != nil {
			// Backup cannot be removed (probably an executable is in use).
			// Append a unique suffix.
			for suffix := 1; ; suffix++ {
				deployBackupDir = fmt.Sprint(deployDir+"-bkp", suffix)
				if !isDir(deployBackupDir) || os.RemoveAll(deployBackupDir) == nil {
					break
				}
			}
		}
		if err := os.Rename(deployDir, deployBackupDir); err != nil {
			return fmt.Errorf("failed to rename deployment directory:\n%w", err)
		}
		// Put back the deploy directory when we're done
		defer func() {
			os.RemoveAll(deployDir)
			os.Rename(deployBackupDir, deployDir)
		}()
		if err := os.MkdirAll(deployDir, 0o777); err != nil {
			return fmt.Errorf("failed to create new deploy directory:\n%w", err)
		}
	}

	// Deploy the instrumented Windows host so RunUBT drives it during profiling.
	// All targets use the Windows host binaries and resources. Linux linking
	// also needs matching compiler-rt runtimes in the Linux deploy root, but
	// does not need a Linux host compiler.
	if err := b.copyHostBinaries(cfg); err != nil {
		return err
	}
	if err := b.copySharedResources(cfg); err != nil {
		return err
	}
	if err := b.copyCompilerRTRuntimes(linuxX64, cfg.Version); err != nil {
		return err
	}
	// UBT validates the compiler's version and keys its caches on this build id.
	if err := b.writeBuildVersionFile(cfg.Host, cfg.Version); err != nil {
		return err
	}

	profrawDir := path.Join(b.intermediateDir(cfg.Version), "profraw")
	os.RemoveAll(profrawDir)
	if err := os.MkdirAll(profrawDir, 0o777); err != nil {
		return fmt.Errorf("failed to create profraw directory:\n%w", err)
	}
	defer os.RemoveAll(profrawDir)

	b.do("instrumenting build", func() error {
		// The targets compiled to collect profiles. UBT splits each `-Target=`
		// value into its own argument list, so an option written inside one of
		// these strings applies to that target alone and cannot affect the
		// others. Native execution with -NoUBA cannot resolve UBA virtual paths
		// or produce RadObj files, so disable both for the profiling targets.
		targets := []string{
			`-Target=FortniteServerVkPlay Win64 Shipping -NoVFS -NoRadObj`,
			`-Target=FortniteServerVkPlay LinuxArm64 Shipping -NoVFS -NoRadObj`,
			`-Target=UnrealEditorFortnite Win64 Development -VkLinkType=Modular -NoVFS -NoRadObj`,
		}
		// Spell out the full path to RunUBT.bat. cmd resolves a bare name against
		// the working directory only when NoDefaultCurrentDirectoryInExePath is
		// unset, and some shells set it.
		runUBT := filepath.Join(b.paths.ProjectRoot, "RunUBT.bat")

		cleanArgs := append([]string{"/C", runUBT, "-Clean"}, targets...)
		if _, err := b.invoke("cmd", b.paths.ProjectRoot, cleanArgs...); err != nil {
			return err
		}

		buildArgs := append([]string{"/C", runUBT, "-NoUBA"}, targets...)
		buildEnv := map[string]string{"LLVM_PROFILE_FILE": path.Join(profrawDir, "%p.profraw")}
		_, err := b.invokeWithEnv("cmd", b.paths.ProjectRoot, buildEnv, buildArgs...)
		return err
	})

	return b.do("merging profraw -> profdata", func() error {
		if isFile(profdata) {
			if err := b.p4Edit(profdata); err != nil {
				return err
			}
		}
		_, err := b.invoke(path.Join(cfg.Version.bootstrapDir(b.paths), "bin/llvm-profdata.exe"),
			b.paths.ProfDataDir,
			"merge",
			"-output="+profdata,
			path.Join(profrawDir, "*.profraw"))
		return err
	})
}

// Compares hash to the file content of hashCachePath.
// Calls lazyTask if the file at hashCachePath does not exist, or the hash content differs.
// Saves the hash to hashCachePath if lazyTask executed without error.
func (b *Builder) runIfHashDiffers(hash, hashCachePath string, lazyTask func() error) error {
	run := true
	if isFile(hashCachePath) {
		content, err := os.ReadFile(hashCachePath)
		if err != nil {
			return fmt.Errorf("failed to hash cache from '%v'\n%w", hashCachePath, err)
		}
		run = string(content) != hash
	}
	if run {
		if err := lazyTask(); err != nil {
			return err
		}
	}
	if err := os.WriteFile(hashCachePath, []byte(hash), 0666); err != nil {
		b.log("failed to write hash to '%v': %v", hashCachePath, err)
	}
	return nil
}

// runs tests for the given clang configuration. When the command line named
// specific tests, only those are run; otherwise lit is pointed at the root of
// the suite and runs all of it.
func (b *Builder) testClang(cfg ClangBuildConfig) error {
	buildDir := b.buildDir(cfg.Version, clang, cfg.flavor())
	testDir := b.testDir(cfg.Version, clang, cfg.flavor())

	testPaths, what := b.testPaths, "lit tests"
	if len(testPaths) == 0 {
		testPaths = []string{b.paths.Lit}
	} else {
		what = "lit tests for " + strings.Join(b.testPatterns, ", ")
	}

	args := []string{buildDir + `/bin/llvm-lit.py`}
	args = append(args, testPaths...)
	args = append(args,
		`--path=`+buildDir+`/bin`,
		`--verbose`,
		`--param`, `OUTPUT_DIR=`+testDir,
		`--param`, `EPIC_CLANG_PROJECT_ROOT=`+b.paths.ProjectRoot,
		`--param`, `SYSROOT_X64_DIR=`+b.sysrootDir(cfg.Version)+`/x86_64-unknown-linux-gnu`,
		`--param`, `SYSROOT_AARCH64_DIR=`+b.sysrootDir(cfg.Version)+`/aarch64-unknown-linux-gnueabi`,
		// libc++ is built here rather than shipped inside the sysroot, so its
		// headers are a separate parameter. lit compiles with -nostdinc++, so
		// this is the only C++ header path the tests get.
		`--param`, `LIBCXX_X64_DIR=`+b.realInstallDir(cfg.Version, libCxx, tripleLinuxX64),
		`--param`, `LIBCXX_AARCH64_DIR=`+b.realInstallDir(cfg.Version, libCxx, tripleLinuxArm64),
		`--param`, `WINDOWS_SYSTEM_INCLUDES=`+strings.Join(b.windowsSystemIncludes(), ";"),
		// The libFuzzer tests link and run Windows x64 executables, against the
		// compiler-rt runtimes built here and the CRT and SDK import libraries.
		`--param`, `COMPILER_RT_WINDOWS_X64_LIB_DIR=`+b.realInstallDir(cfg.Version, compilerRT, tripleWinX64)+`/lib/`+tripleWinX64,
		`--param`, `WINDOWS_X64_LIB_DIRS=`+strings.Join([]string{b.paths.VSLibX64, b.paths.WindowsKitLibUcrtX64, b.paths.WindowsKitLibUmX64}, ";"),
	)

	// Whatever is being run, it is run four times. The verifying runs check the
	// IR after each pass phase, and the plain runs exercise the configuration the
	// compiler actually ships in. Each of those runs once in the instrumentation
	// mode the compiler uses by default and once in the early instrumentation
	// mode, which clones and instruments the closed variants before optimization.
	runLit := func(extraArgs string) error {
		args := append(slices.Clone(args), `--param`, `EXTRA_ARGS="`+extraArgs+`"`)
		args, err := expandList(args, cfg.Version.pathReplacements(b.paths))
		if err != nil {
			return err
		}
		_, err = b.invoke(b.tools.python, b.paths.Lit, args...)
		return err
	}
	const verify = ` -Xclang -mllvm -Xclang -autortfm-verify`
	const early = ` -Xclang -mllvm -Xclang -autortfm-early-instrumentation`
	b.do("running "+what+" with verification", func() error {
		return runLit(verify)
	})
	b.do("running "+what+" without verification", func() error {
		return runLit(``)
	})
	b.do("running "+what+" in the early instrumentation mode with verification", func() error {
		return runLit(early + verify)
	})
	b.do("running "+what+" in the early instrumentation mode without verification", func() error {
		return runLit(early)
	})
	return b.err
}

// resolveTestPatterns expands the test globs given on the command line into the
// test files and directories that lit should be pointed at. Each pattern is a
// file glob in the syntax of filepath.Match, taken relative to litRoot, so
// "AutoRTFM/Linkage" names a whole directory and "AutoRTFM/*/ICFFoldSafety.cpp"
// finds one test without spelling out the directory it sits in. A wildcard
// matches within a single path component, as it does in a shell, so the depth
// of the pattern has to match the depth of the test.
//
// A pattern that matches nothing is an error, because the alternative is
// silently running fewer tests than were asked for. Matches are returned in the
// order the patterns were given, with any match that another one already covers
// dropped. Handing lit the same test twice runs two copies of it at once, and
// they collide over the output files they share.
func resolveTestPatterns(litRoot string, patterns []string) ([]string, error) {
	litRoot = strings.TrimSuffix(filepath.ToSlash(litRoot), "/")
	paths, seen := []string{}, map[string]bool{}
	for _, pattern := range patterns {
		full := filepath.ToSlash(pattern)
		if !filepath.IsAbs(full) {
			full = path.Join(litRoot, full)
		}
		matches, err := filepath.Glob(full)
		if err != nil {
			return nil, fmt.Errorf("test pattern '%v' is malformed: %w", pattern, err)
		}
		if len(matches) == 0 {
			return nil, fmt.Errorf("test pattern '%v' matches no test file or directory under '%v'", pattern, litRoot)
		}
		kept := 0
		for _, match := range matches {
			match = filepath.ToSlash(match)
			if !isUnderDir(litRoot, match) {
				return nil, fmt.Errorf("test pattern '%v' matches '%v', which is outside the lit suite at '%v'", pattern, match, litRoot)
			}
			// The Inputs directories hold auxiliary files for the tests beside
			// them rather than tests of their own, which is why lit.cfg excludes
			// them from discovery. Neither a wildcard nor an explicit path drags
			// them back in.
			if path.Base(match) == litInputsDirName {
				continue
			}
			kept++
			if !seen[match] {
				seen[match] = true
				paths = append(paths, match)
			}
		}
		if kept == 0 {
			return nil, fmt.Errorf("test pattern '%v' matches only %v directories, which hold auxiliary files rather than tests", pattern, litInputsDirName)
		}
	}
	return dropCoveredPaths(paths), nil
}

// dropCoveredPaths removes every path that another path in the list already
// contains, keeping the order of those that remain. A directory covers the
// tests beneath it, so naming both it and one of its tests would otherwise ask
// lit to run that test twice.
func dropCoveredPaths(paths []string) []string {
	kept := make([]string, 0, len(paths))
	for _, p := range paths {
		covered := false
		for _, other := range paths {
			if other != p && isUnderDir(other, p) {
				covered = true
				break
			}
		}
		if !covered {
			kept = append(kept, p)
		}
	}
	return kept
}

// litInputsDirName is the directory name that lit.cfg excludes from test
// discovery.
const litInputsDirName = "Inputs"

// isUnderDir reports whether the slash-separated path p is dir or sits beneath
// it. Both are compared case-insensitively, since the build only runs tests on
// Windows, where the file system is too.
func isUnderDir(dir, p string) bool {
	dir, p = strings.ToLower(strings.TrimSuffix(dir, "/")), strings.ToLower(p)
	return p == dir || strings.HasPrefix(p, dir+"/")
}

// copyHostBinaries copies the compiler binaries for a single built host into its
// deploy directory, e.g. Engine/Binaries/Win64/EpicClang/23/bin/arm64. Only the
// binaries are host specific; the resource headers and runtimes are deployed
// once per OS root by copySharedResources.
func (b *Builder) copyHostBinaries(cfg ClangBuildConfig) error {
	// Read from real on-disk paths — these are just file copies, no need to
	// route through substDrive.
	installDir := b.realInstallDir(cfg.Version, clang, cfg.flavor())
	binDir := b.hostBinDir(cfg.Host, cfg.Version)

	type DstSrc struct {
		dst, src string
	}

	// Each host operating system determines the executable suffix, which is the
	// same in the install tree and the deploy directory, and which compiler driver
	// is shipped. The driver deploys under an Epic-specific name.
	var exeSuffix, driver, epicDriver string
	switch cfg.Host.os {
	case platform.Windows:
		exeSuffix, driver, epicDriver = ".exe", "clang-cl", "EpicClang-cl"
	case platform.Linux, platform.Mac:
		exeSuffix, driver, epicDriver = "", "clang++", "EpicClang++"
	default:
		panic(fmt.Sprintf("no deployable binaries for host operating system %q", cfg.Host.os))
	}
	installed := func(name string) string { return path.Join(installDir, "bin", name+exeSuffix) }
	deployed := func(name string) string { return path.Join(binDir, name+exeSuffix) }

	files := []DstSrc{{dst: deployed(epicDriver), src: installed(driver)}}
	// A PGO-instrumented build omits clang-tools-extra, so it has no language
	// server or clang-tidy to deploy.
	if !cfg.IsPGOInstrumented {
		files = append(files,
			DstSrc{dst: deployed("EpicClangd"), src: installed("clangd")},
			DstSrc{dst: deployed("clang-tidy"), src: installed("clang-tidy")},
		)
	}
	for _, tool := range llvmToolsToDeploy {
		files = append(files, DstSrc{dst: deployed(tool), src: installed(tool)})
	}

	for _, copy := range files {
		if !isFile(copy.src) {
			return fmt.Errorf("file '%s' does not exist", copy.src)
		}
		if err := copyFile(copy.dst, copy.src); err != nil {
			return err
		}
	}
	return nil
}

// copySharedResources copies the host-independent clang resource headers and the
// applicable per-target compiler-rt runtimes into a host OS deploy root. The
// clang resource headers are taken from cfg's clang install (any host of the OS
// produces identical headers). Only the targets applicable to the host OS are
// shipped, keyed by target architecture: Windows-target runtimes under the Win64
// root's lib/{x64,arm64}, Linux targets under the Linux root's lib/{x64,arm64}
// and lib/<triple>, and Darwin runtimes under the Mac root's lib/darwin. System
// sanitizer ignorelists live under share/ in every root.
// This is idempotent and only needs to run once per OS root.
func (b *Builder) copySharedResources(cfg ClangBuildConfig) error {
	clangInstall := b.realInstallDir(cfg.Version, clang, cfg.flavor())
	includeDir := b.deployIncludeDir(cfg.Host, cfg.Version)

	// clang builtin resource headers -> <root>/include (one copy, shared across
	// host architectures).
	includeSrc := path.Join(clangInstall, fmt.Sprintf("lib/clang/%d/include", cfg.Version.major))
	if !isDir(includeSrc) {
		return fmt.Errorf("directory '%s' does not exist", includeSrc)
	}
	if err := copyDir(includeDir, includeSrc); err != nil {
		return err
	}

	// compiler-rt sanitizer headers -> <root>/include/sanitizer. These are
	// target independent, so any target's install will do.
	sanitizerSrc := path.Join(b.realInstallDir(cfg.Version, compilerRT, compilerRTTargets[0].triple), "include/sanitizer")
	if err := copyDir(path.Join(includeDir, "sanitizer"), sanitizerSrc); err != nil {
		return err
	}

	// System sanitizer ignorelists are target independent. A Mac builds no
	// Linux runtimes, so it takes them from its Darwin runtimes.
	shareTriple := tripleLinuxX64
	if cfg.Host.os == platform.Mac {
		shareTriple = tripleMacArm64
	}
	shareSrc := path.Join(b.realInstallDir(cfg.Version, compilerRT, shareTriple), "share")
	if err := copyDir(path.Join(b.deployVersionDir(cfg.Host, cfg.Version), "share"), shareSrc); err != nil {
		return err
	}

	return b.copyCompilerRTRuntimes(cfg.Host, cfg.Version)
}

// copyCompilerRTRuntimes copies the applicable runtimes into a host OS deploy
// root without requiring a clang host install.
func (b *Builder) copyCompilerRTRuntimes(host HostType, llvmVersion LLVMVersion) error {
	// Per-target compiler-rt runtimes -> <root>/lib/<targetArch>. With
	// LLVM_ENABLE_PER_TARGET_RUNTIME_DIR the runtimes install into
	// lib/<triple> with un-suffixed file names; we flatten each into the
	// arch-named deploy directory under the matching host OS root.
	for _, target := range compilerRTTargets {
		if target.os != host.os {
			continue
		}
		rtInstall := b.realInstallDir(llvmVersion, compilerRT, target.triple)

		// The Darwin runtimes go to lib/darwin, where the clang driver looks for
		// them, rather than under an architecture. Each one is a fat library
		// named for the OS, so the directory holds every architecture built.
		if target.os == platform.Mac {
			src := path.Join(rtInstall, "lib", "darwin")
			if !isDir(src) {
				return fmt.Errorf("directory '%s' does not exist", src)
			}
			if err := copyDir(path.Join(b.deployVersionDir(host, llvmVersion), "lib", "darwin"), src); err != nil {
				return err
			}
			continue
		}

		src := path.Join(rtInstall, "lib", target.triple)
		if !isDir(src) {
			return fmt.Errorf("directory '%s' does not exist", src)
		}
		if err := copyDir(b.deployTargetLibDir(host, llvmVersion, target.arch), src); err != nil {
			return err
		}
		// The Linux clang driver resolves un-suffixed runtimes under lib/<triple>.
		if target.os == platform.Linux {
			dst := path.Join(b.deployVersionDir(host, llvmVersion), "lib", target.triple)
			if err := copyDir(dst, src); err != nil {
				return err
			}
		}
	}

	return nil
}

// copies the required files out of compiler-rt and clang to the deploy
// directories for all LLVM versions in allLLVMVersions with deployToP4 set to
// true, and then p4 reconciles the deploy directory. Only the deploy roots of
// the hosts this machine builds are touched.
func (b *Builder) deploy() error {
	deployDirs := []string{}
	for _, hostOS := range hostOSes() {
		deployDirs = append(deployDirs, deployRootFor(hostOS, b.paths))
	}

	// Special handling for clangd as it might be in use, and that would cause
	// deletion to fail. Check every built Windows host's bin directory.
	for _, llvmVersion := range allLLVMVersions {
		if !llvmVersion.deployToP4 {
			continue
		}
		for _, host := range hostsToBuild {
			if host.os != platform.Windows {
				continue
			}
			clangd := path.Join(b.hostBinDir(host, llvmVersion), "EpicClangd.exe")
			if !isFile(clangd) {
				continue
			}
			if os.Remove(clangd) != nil {
				// Move clangd to the intermediate directory so we can update the executable
				// even if it is currently being run. Use the real on-disk path here so
				// deploy does not depend on substDrive being mapped.
				intermediateDir := b.realIntermediateDir(llvmVersion)
				var err error
				for i := range 10 {
					dst := path.Join(intermediateDir, fmt.Sprintf("active-clangd.exe.%d", i))
					os.Remove(dst)
					err = os.Rename(clangd, dst)
					if err == nil {
						break
					}
				}
				if err != nil {
					return fmt.Errorf("failed to move '%v' to '%v'\n%w", clangd, intermediateDir, err)
				}
			}
		}
	}

	// Delete all the files in the deploy directories
	for _, deployDir := range deployDirs {
		if isDir(deployDir) {
			if err := os.RemoveAll(deployDir); err != nil {
				return fmt.Errorf("failed to delete '%v'\n%w", deployDir, err)
			}
		}
	}

	// Copy the files. Each built host contributes its binaries; the shared
	// resource tree (headers + per-target runtimes) is written once per OS root.
	for _, llvmVersion := range allLLVMVersions {
		if !llvmVersion.deployToP4 {
			continue
		}
		for _, host := range hostsToBuild {
			if err := b.copyHostBinaries(ClangBuildConfig{Version: llvmVersion, Host: host}); err != nil {
				return err
			}
		}
		// The shared resources and the build version file are written once per
		// host OS root, from the first host built for that OS.
		for _, hostOS := range hostOSes() {
			host := hostsToBuild[slices.IndexFunc(hostsToBuild, func(h HostType) bool { return h.os == hostOS })]
			if err := b.copySharedResources(ClangBuildConfig{Version: llvmVersion, Host: host}); err != nil {
				return err
			}
			if err := b.writeBuildVersionFile(host, llvmVersion); err != nil {
				return err
			}
		}
	}

	// Open and type the deploy dirs in p4 so a manual/local deploy leaves a submittable
	// changelist. Skipped with -skip-p4-reconcile (e.g. CI), where a BuildGraph <Reconcile> owns it.
	if !b.skipP4Reconcile {
		// Reconcile the deploy directories
		for _, deployDir := range deployDirs {
			if err := b.p4Reconcile(deployDir); err != nil {
				return err
			}
		}

		// Set the executable file type on all the deployed host binaries.
		for _, llvmVersion := range allLLVMVersions {
			if !llvmVersion.deployToP4 {
				continue
			}
			for _, host := range hostsToBuild {
				files, err := filepath.Glob(path.Join(b.hostBinDir(host, llvmVersion), "*"))
				if err != nil {
					return fmt.Errorf("failed to glob executables:\n%w", err)
				}
				if len(files) == 0 {
					return fmt.Errorf("glob for executables in %v returned no files", b.hostBinDir(host, llvmVersion))
				}
				for _, file := range files {
					b.p4SetFileType(file, "binary+x")
				}
			}
		}
	}

	return nil
}

// tools used by the build script
type Tools struct {
	cmake    string
	makensis string
	git      string
	ninja    string
	p4       string
	python   string
	ubaNinja string
}

// finds all the executable tools from rootPaths or on PATH
func findTools(rootPaths RootPaths) (Tools, error) {
	// The engine tree carries Windows builds of every tool it supplies. A Mac
	// takes CMake from the same directory, Python from the bin directory of the
	// engine's Mac Python, and ninja from PATH.
	exeExt, python, pythonDir, ninjaDir := ".exe", "python", rootPaths.PythonBin, rootPaths.NinjaBin
	if nativeHost.os == platform.Mac {
		exeExt, python, pythonDir, ninjaDir = "", "python3", path.Join(rootPaths.PythonBin, "bin"), ""
	}

	tools := Tools{}
	for _, tool := range []struct {
		name     string
		dir      string
		path     *string
		optional bool
	}{
		{name: "cmake", path: &tools.cmake, dir: rootPaths.CMakeBin},
		{name: "git", path: &tools.git},
		{name: "ninja", path: &tools.ninja, dir: ninjaDir},
		{name: "p4", path: &tools.p4},
		{name: python, path: &tools.python, dir: pythonDir},
		{name: "UbaNinja", path: &tools.ubaNinja, dir: rootPaths.UbaBin, optional: true},
		{name: "makensis", path: &tools.makensis, dir: rootPaths.NSISBin, optional: true},
	} {
		if tool.dir != "" {
			path := path.Join(tool.dir, tool.name+exeExt)
			if !tool.optional && !isFile(path) {
				return Tools{}, fmt.Errorf("could not '%v' at '%v'", tool.name, path)
			}
			*tool.path = path
		} else {
			path, err := exec.LookPath(tool.name)
			if err != nil {
				return Tools{}, fmt.Errorf("could not find path to '%v'\n%w", tool.name, err)
			}
			*tool.path = path
		}
	}

	return tools, nil
}

// revision is the revision to query, e.g. "HEAD"
func (b *Builder) revParse(repo string, revision string) (string, error) {
	out, err := b.invoke(b.tools.git, repo, "rev-parse", revision)
	if err != nil {
		return "", fmt.Errorf("failed to determine revision '%v' for '%v'\n%w", revision, repo, err)
	}
	return strings.TrimSpace(out), nil
}

// returns true if the repo HEAD is at the given revision
func (b *Builder) isHeadAt(repo string, revision string) (bool, error) {
	head, err := b.revParse(repo, "HEAD")
	if err != nil {
		return false, err
	}
	query, err := b.revParse(repo, revision)
	if err != nil {
		return false, err
	}
	return head == query, nil
}

// mkdirUsable creates dir and any missing parents. On a Unix host it also gives
// the owner full access to every directory between paths.Intermediate and dir,
// because a directory that lacks the owner's execute bit cannot be entered, so
// nothing beneath it could be created or read.
func (b *Builder) mkdirUsable(dir string) error {
	rel, err := filepath.Rel(b.paths.Intermediate, dir)
	if runtime.GOOS == "windows" || err != nil || rel == ".." || strings.HasPrefix(filepath.ToSlash(rel), "../") {
		return os.MkdirAll(dir, 0o777)
	}
	current := b.paths.Intermediate
	for _, part := range append([]string{"."}, strings.Split(filepath.ToSlash(rel), "/")...) {
		current = path.Join(current, part)
		info, err := os.Stat(current)
		if os.IsNotExist(err) {
			if err := os.Mkdir(current, 0o777); err != nil {
				return err
			}
			continue
		}
		if err != nil {
			return err
		}
		if info.IsDir() && info.Mode().Perm()&0o700 != 0o700 {
			if err := os.Chmod(current, info.Mode().Perm()|0o700); err != nil {
				return err
			}
		}
	}
	return nil
}

// fetches (but does not check out) the git tag from the remote repo
func (b *Builder) fetchTag(repo string, remote string, tag string) error {
	if !isDir(path.Join(repo, ".git")) {
		if err := b.mkdirUsable(repo); err != nil {
			return fmt.Errorf("could not create directory at '%v'\n%w", repo, err)
		}
		if _, err := b.invoke(b.tools.git, repo, "init"); err != nil {
			return fmt.Errorf("failed to initialize git repo at '%v'\n%w", repo, err)
		}
		if _, err := b.invoke(b.tools.git, repo, "remote", "add", "origin", remote); err != nil {
			return fmt.Errorf("failed to add remote '%v' at '%v'\n%w", remote, repo, err)
		}
	}

	// Nothing here constrains the working tree's line endings, so on Windows git
	// checks the source out with CRLF. That is deliberate: every consumer that
	// cares is already handled closer to where it matters, and forcing LF here
	// would only re-introduce a dependency on the state of an existing checkout.
	//
	//   - Patch files are P4 type text, so the depot always holds LF and each
	//     client syncs the endings it wants; applyAndCachePatches additionally
	//     rewrites patch content to LF before handing it to "git apply".
	//   - The Linux bundle's headers are normalized at staging time, in
	//     normalizeBundleLineEndings, which also covers the headers CMake
	//     generates during the libc++ install and that no git setting can reach.
	//   - The Windows bundle is only ever consumed on Windows, where CRLF
	//     headers are unremarkable.
	if _, err := b.invoke(b.tools.git, repo, "fetch", "origin", fmt.Sprintf("refs/tags/%[1]v:refs/tags/%[1]v", tag)); err != nil {
		return fmt.Errorf("failed to fetch tag '%v' at '%v'\n%w", tag, repo, err)
	}
	return nil
}

// fetches and checks out the git tag from the remote repo
func (b *Builder) checkoutTag(repo string, remote string, tag string) error {
	if err := b.fetchTag(repo, remote, tag); err != nil {
		return err
	}
	if _, err := b.invoke(b.tools.git, repo, "reset", "--hard", tag); err != nil {
		return fmt.Errorf("failed to set head to '%v' at '%v'\n%w", tag, repo, err)
	}
	return nil
}

// returns true if the given tag is an ancestor of (or equal to) HEAD in the repo.
// Returns false if the tag does not exist, the repo is not initialized, or HEAD
// is on a different branch.
func (b *Builder) isTagAncestor(repo, tag string) bool {
	_, err := b.invoke(b.tools.git, repo, "merge-base", "--is-ancestor", tag, "HEAD")
	if err == nil {
		return true
	}
	// git merge-base --is-ancestor exits with code 1 if not an ancestor.
	// Any other failure is also treated as "not ancestor".
	return false
}

// resets the repo to the given tag and cleans untracked files.
func (b *Builder) cleanToTag(repo, tag string) error {
	if _, err := b.invoke(b.tools.git, repo, "reset", "--hard", tag); err != nil {
		return fmt.Errorf("failed to reset repo '%v' to tag '%v'\n%w", repo, tag, err)
	}
	if _, err := b.invoke(b.tools.git, repo, "clean", "-fd"); err != nil {
		return fmt.Errorf("failed to clean repo '%v'\n%w", repo, err)
	}
	return nil
}

// returns the number of commits HEAD is ahead of the given ref.
func (b *Builder) countCommitsAbove(repo, ref string) (int, error) {
	out, err := b.invoke(b.tools.git, repo, "rev-list", "--count", ref+"..HEAD")
	if err != nil {
		return 0, fmt.Errorf("failed to count commits above '%v' in '%v'\n%w", ref, repo, err)
	}
	return strconv.Atoi(strings.TrimSpace(out))
}

// generates patches for all commits above ref by writing them to a temp
// directory via "git format-patch -o". Using -o avoids the --stdout splitting
// issues where patch content boundaries can vary based on the number of
// patches in the series.
func (b *Builder) generateSourcePatches(repo, ref string) ([]patchFile, error) {
	tmpDir, err := os.MkdirTemp("", "source-patches-*")
	if err != nil {
		return nil, fmt.Errorf("failed to create temp dir: %w", err)
	}
	defer os.RemoveAll(tmpDir)

	if _, err := b.invoke(b.tools.git, repo, "format-patch", ref+"..HEAD", "--no-signature", "-o", tmpDir); err != nil {
		return nil, fmt.Errorf("failed to generate patches from source:\n%w", err)
	}

	return readPatches(tmpDir)
}

// calls p4 edit on the given path
func (b *Builder) p4Edit(path string) error {
	dir := path
	if isDir(path) {
		path += "/..."
	} else {
		dir = filepath.Dir(path)
	}
	if _, err := b.invoke(b.tools.p4, dir, "edit", path); err != nil {
		return fmt.Errorf("failed to p4 edit '%v'\n%w", path, err)
	}
	return nil
}

// calls p4 reconcile on the given path
func (b *Builder) p4Reconcile(path string) error {
	dir := path
	if isDir(path) {
		path += "/..."
	} else {
		dir = filepath.Dir(path)
	}
	if _, err := b.invoke(b.tools.p4, dir, "reconcile", path, "-a", "-d", "-e"); err != nil {
		return fmt.Errorf("failed to p4 reconcile '%v'\n%w", path, err)
	}
	return nil
}

// calls "p4 revert -a" on the given path, reverting only files that are open
// for edit / integrate but unchanged from the depot revision. Files open for
// add or delete are left alone.
func (b *Builder) p4RevertUnchanged(path string) error {
	dir := path
	if isDir(path) {
		path += "/..."
	} else {
		dir = filepath.Dir(path)
	}
	if _, err := b.invoke(b.tools.p4, dir, "revert", "-a", path); err != nil {
		return fmt.Errorf("failed to p4 revert -a '%v'\n%w", path, err)
	}
	return nil
}

// invokes p4 to set the file type of filePath to fileType
func (b *Builder) p4SetFileType(filePath, fileType string) error {
	dir := filepath.Dir(filePath)
	if _, err := b.invoke(b.tools.p4, dir, "reopen", "-t", fileType, filePath); err != nil {
		return fmt.Errorf("failed to set p4 file type '%v' for '%v'\n%w", fileType, filePath, err)
	}
	return nil
}

// calls exe with the given args, and returns the captured stdout
func (b *Builder) invoke(exe, dir string, args ...string) (string, error) {
	return b.invokeWithEnv(exe, dir, nil /* env */, args...)
}

// calls exe with the given args and environment and returns the captured stdout
func (b *Builder) invokeWithEnv(exe, dir string, env map[string]string, args ...string) (string, error) {
	var envList []string
	if len(env) > 0 {
		mergedEnv := map[string]string{}
		for _, pair := range os.Environ() {
			kv := strings.SplitN(pair, "=", 2)
			if len(kv) > 1 {
				mergedEnv[kv[0]] = kv[1]
			} else {
				mergedEnv[kv[0]] = ""
			}
		}
		maps.Copy(mergedEnv, env)
		keys := []string{}
		for key := range mergedEnv {
			keys = append(keys, key)
		}
		sort.Strings(keys)
		for _, key := range keys {
			envList = append(envList, key+"="+mergedEnv[key])
		}
	}

	var out string
	b.verbose("running: %v", strings.Join(append([]string{exe}, args...), " "))
	b.verbose("working dir: %v", dir)
	outBuf := &bytes.Buffer{}
	combinedBuf := &bytes.Buffer{}
	cmd := exec.Command(exe, args...)
	cmd.Dir = dir
	cmd.Env = envList

	if b.isVerbose {
		cmd.Stdout = io.MultiWriter(os.Stdout, outBuf)
		cmd.Stderr = io.MultiWriter(os.Stderr)
	} else {
		combinedBufWriter := ConcurrentWriter{w: combinedBuf}
		if stdoutIsTerminal {
			buildProgressWriter := newProgressWriter(b.treePrefix(), os.Stdout)
			defer buildProgressWriter.Close()
			cmd.Stdout = io.MultiWriter(outBuf, &combinedBufWriter, buildProgressWriter)
		} else {
			cmd.Stdout = io.MultiWriter(outBuf, &combinedBufWriter)
		}
		cmd.Stderr = &combinedBufWriter
	}
	if err := cmd.Run(); err != nil {
		if b.isVerbose {
			return "", fmt.Errorf("command '%v %v' failed with %w", exe, strings.Join(args, " "), err) // output already printed
		} else {
			return "", fmt.Errorf("command '%v %v' failed with %w:\n%v", exe, strings.Join(args, " "), err, combinedBuf.String())
		}
	}
	out = outBuf.String()
	return out, nil
}

var (
	reBuildStep    = regexp.MustCompile(`\[(\d+)/(\d+)\](?: (.*)+)?`)
	reSwitchTarget = regexp.MustCompile(`\*\* For ([\w-]+) \*\*`)
	spinSymbols    = []rune{'⣷', '⣯', '⣟', '⡿', '⢿', '⣻', '⣽', '⣾'}
	blockSymbols   = []rune{'▏', '▎', '▍', '▌', '▋', '▊', '▉'}
)

// ANSI escape sequences
const (
	ansiEsc           = "\u001B["
	ansiEscEraseLine  = ansiEsc + "2K"
	ansiEscCursorLeft = ansiEsc + "G"
	ansiEscNormal     = ansiEsc + "0m"
	ansiEscFaint      = ansiEsc + "2m"
	ansiEscRed        = ansiEsc + "31m"
	ansiEscGreen      = ansiEsc + "32m"
	ansiEscBlue       = ansiEsc + "34m"
)

// Returns a writer that reports build progress on a single line.
type progressWriter struct {
	prefix        string
	out           io.Writer
	start         time.Time
	pending       string
	hasPrinted    bool
	currentTarget string
	statusCount   int
}

func newProgressWriter(prefix string, out io.Writer) io.WriteCloser {
	return &progressWriter{prefix: prefix, out: out, start: time.Now()}
}

func (w *progressWriter) Write(out []byte) (n int, err error) {
	lines := strings.Split(string(out), "\n")
	for _, line := range lines[:len(lines)-1] {
		line = strings.Trim(line, "\r")
		if len(w.pending) > 0 {
			line = string(w.pending) + line
			w.pending = ""
		}
		if err := w.onLine(line); err != nil {
			return len(out), err
		}
	}
	if lastLine := lines[len(lines)-1]; len(lastLine) > 0 {
		w.pending = lastLine
	}
	return len(out), nil
}

func (w *progressWriter) Close() error {
	if w.hasPrinted {
		fmt.Fprint(w.out, ansiEscEraseLine, ansiEscCursorLeft)
	}
	return nil
}

func (w *progressWriter) onLine(line string) error {
	if match := reSwitchTarget.FindStringSubmatch(line); len(match) == 2 {
		w.currentTarget = match[1]
		return nil
	}
	if match := reBuildStep.FindStringSubmatch(line); len(match) >= 3 {
		buf := &bytes.Buffer{}
		if w.hasPrinted {
			fmt.Fprint(buf, ansiEscEraseLine, ansiEscCursorLeft)
		}
		w.hasPrinted = true

		fmt.Fprint(buf, w.prefix)

		const progressWidth = 20
		step, _ := strconv.Atoi(match[1])
		count, _ := strconv.Atoi(match[2])
		desc := ""
		if len(match) >= 3 {
			desc = match[3]
		}
		progressRatio := float64(step) / float64(count)

		fmt.Fprint(buf, string(spinSymbols[w.statusCount%len(spinSymbols)]))
		w.statusCount++
		fmt.Fprint(buf, ansiEscFaint, " [", ansiEscNormal, ansiEscGreen)
		numSolidBlocks := progressRatio * (progressWidth - 1)
		for range int(numSolidBlocks) {
			fmt.Fprint(buf, "▉")
		}
		fract := numSolidBlocks - math.Floor(numSolidBlocks)
		fmt.Fprint(buf, string(blockSymbols[int(fract*float64(len(blockSymbols)))]))
		for range progressWidth - int(numSolidBlocks) {
			fmt.Fprint(buf, " ")
		}
		fmt.Fprint(buf, ansiEscNormal, ansiEscFaint, "] ")

		if w.currentTarget != "" {
			fmt.Fprint(buf, ansiEscBlue, w.currentTarget, ": ")
		}

		fmt.Fprint(buf, ansiEscFaint)
		fmt.Fprintf(buf, "[%v/%v] ", step, count)

		if step > 0 {
			itemAvrTime := time.Since(w.start) / time.Duration(step)
			remaining := count - step
			mins := int((time.Duration(remaining) * itemAvrTime).Minutes())
			if mins > 0 {
				fmt.Fprintf(buf, "~%vm ", mins)
			}
		}

		if len(desc) <= 100 {
			fmt.Fprint(buf, ansiEscNormal, desc)
		} else {
			fmt.Fprint(buf,
				ansiEscNormal, desc[:50],
				ansiEscFaint, "…",
				ansiEscNormal, desc[len(desc)-49:])
		}

		_, err := w.out.Write(buf.Bytes())
		return err
	}
	return nil
}

// A wrapper helper for hierarchical build steps.
// Logs the step, and then executes action. If action returns an error then all
// future calls to do() will become no-op.
// Returns nil if no errors have been raised, or the first error returned by
// action or any past action.
func (b *Builder) do(description string, action func() error) error {
	if b.err != nil {
		return b.err
	}
	b.log("%v...", description)
	b.stepDepth++
	start := time.Now()
	err := action()
	duration := time.Since(start)
	if err != nil && b.err == nil && err != errErrorAlreadyPrinted {
		fmt.Printf("%vfailed in %v: %v%v%v\n", b.treePrefix(), duration, ansiEscRed, err, ansiEscNormal)
		err = errErrorAlreadyPrinted
		b.err = err
	}
	fmt.Printf("%vdone in %v\n", b.treePrefix(), duration)
	b.stepDepth--
	return err
}

// Returns the tree prefix to use on log messages
func (b *Builder) treePrefix() string {
	if b.stepDepth > 0 {
		return strings.Repeat("│  ", b.stepDepth-1) + "└─ "
	}
	return "└─ "
}

// logs the message
func (b *Builder) log(msg string, args ...any) {
	var indent string
	if b.stepDepth >= 1 {
		indent = strings.Repeat("│  ", b.stepDepth-1) + "├─ "
	}
	for _, line := range strings.Split(fmt.Sprintf(msg, args...), "\n") {
		fmt.Println(indent + line)
	}
}

type conflictChoice int

const (
	chooseSource conflictChoice = iota // keep the git (source) version
	chooseP4                           // keep the P4 (perforce) version
)

// promptConflictResolution asks the user to pick source (git) or P4 to
// resolve a patch conflict. If stdin is not a terminal, returns an error.
func promptConflictResolution(patchIndex int, patchName, description string) (conflictChoice, error) {
	if !stdoutIsTerminal {
		if patchName != "" {
			return 0, fmt.Errorf("conflict at patch %d (%v): %s. Manual resolution required", patchIndex, patchName, description)
		}
		return 0, fmt.Errorf("conflict at patch %d: %s. Manual resolution required", patchIndex, description)
	}
	reader := bufio.NewReader(os.Stdin)
	for {
		if patchName != "" {
			fmt.Printf("Conflict at patch %d (%v): %s.\n", patchIndex, patchName, description)
		} else {
			fmt.Printf("Conflict at patch %d: %s.\n", patchIndex, description)
		}
		fmt.Print("Pick version to keep - [s]ource (git) or [p]4 (perforce)? ")
		input, _ := reader.ReadString('\n')
		input = strings.TrimSpace(strings.ToLower(input))
		switch input {
		case "s", "source", "git":
			return chooseSource, nil
		case "p", "p4", "perforce":
			return chooseP4, nil
		default:
			fmt.Println("Please enter 's' for source (git) or 'p' for P4 (perforce).")
		}
	}
}

// logs the message if verbose printing is enabled
func (b *Builder) verbose(msg string, args ...any) {
	if b.isVerbose {
		b.log(msg, args...)
	}
}

// Filesystem helpers, aliased from the shared fs package so that both this
// build tool and the symbolize tool use one implementation. The aliases keep
// the existing unqualified call sites (isFile, mkdir, ...) unchanged.
var (
	isFile   = fs.IsFile
	isDir    = fs.IsDir
	mkdir    = fs.Mkdir
	copyFile = fs.CopyFile
	copyDir  = fs.CopyDir
)

// returns a hex formatted SHA256 of the input string
func hash(s string) string {
	h := sha256.New()
	h.Write([]byte(s))
	return fmt.Sprintf("%x", h.Sum(nil))
}

// hashDirInto walks dir in a deterministic (lexical) order and folds every file's
// directory-relative path and content into h. A non-existent directory is skipped
// so a missing optional overlay does not change the result. Paths are normalized
// to forward slashes so the hash is independent of the host OS, and every file is
// treated as text with its line endings folded to LF.
func hashDirInto(h io.Writer, dir string) error {
	if !isDir(dir) {
		return nil
	}
	return filepath.Walk(dir, func(p string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if info.IsDir() {
			return nil
		}
		rel, err := filepath.Rel(dir, p)
		if err != nil {
			return err
		}
		content, err := os.ReadFile(p)
		if err != nil {
			return err
		}
		content = bytes.ReplaceAll(content, []byte("\r\n"), []byte("\n"))
		// Length-prefix the path and content so the boundaries between the path,
		// the content, and the next file are unambiguous.
		fmt.Fprintf(h, "file\x00%s\x00%d\x00", filepath.ToSlash(rel), len(content))
		_, err = h.Write(content)
		return err
	})
}

// PatchCacheEntry stores the filename and normalized content hash of a single patch.
type PatchCacheEntry struct {
	File string `json:"file"`
	Hash string `json:"hash"`
}

var (
	reFromLine     = regexp.MustCompile(`(?m)^From [0-9a-f]{40} .*\n`)
	reFromHeader   = regexp.MustCompile(`(?m)^From: .*\n`)
	reDateHeader   = regexp.MustCompile(`(?m)^Date: .*\n`)
	reIndexLine    = regexp.MustCompile(`(?m)^index [0-9a-f]+\.\.[0-9a-f]+( \d+)?\n`)
	rePatchSubject = regexp.MustCompile(`(?m)^(Subject: )\[PATCH[^\]]*\] `)
	reGitTrailer   = regexp.MustCompile(`(?m)\n-- \n[\s\S]*$`)
)

// stripPatchMetadata removes personal metadata and volatile headers from
// git format-patch output, producing a clean patch suitable for P4 storage.
// It strips the "From <sha>" line, the From: and Date: headers, the
// "[PATCH N/M]" subject prefix, the git version trailer, and the per-file
// index lines. The subject, body, diffstat, and diff hunks are kept.
func stripPatchMetadata(content string) string {
	content = strings.ReplaceAll(content, "\r\n", "\n")
	content = reFromLine.ReplaceAllString(content, "")
	content = reFromHeader.ReplaceAllString(content, "")
	content = reDateHeader.ReplaceAllString(content, "")
	content = rePatchSubject.ReplaceAllString(content, "${1}")
	content = reGitTrailer.ReplaceAllString(content, "\n")
	content = stripIndexLines(content)
	content = strings.TrimLeft(content, "\n")
	return content
}

// stripIndexLines removes the "index <old>..<new> <mode>" line from each file
// diff in the patch. Those blob hashes describe whatever the tree happened to
// look like when the patch was generated, so they churn every time an earlier
// patch in the series is touched and they go stale the moment a patch file is
// hand-edited. "git apply" locates text hunks by their surrounding context and
// never consults them, so dropping the line yields a patch that still applies
// correctly and carries no volatile metadata. Any file mode a patch needs
// to communicate is carried by the "new file mode" or "old mode"/"new mode"
// lines, which are left in place.
//
// Binary hunks are the exception, because there "git apply" reconstructs the
// file from the blob named in the index line. A patch containing one is
// returned untouched.
func stripIndexLines(content string) string {
	if strings.Contains(content, "GIT binary patch") || strings.Contains(content, "\nBinary files ") {
		return content
	}
	return reIndexLine.ReplaceAllString(content, "")
}

// hashPatch returns the SHA-256 of a patch's content with its volatile metadata
// removed, so that two patches expressing the same change compare equal
// regardless of who generated them or when.
func hashPatch(content string) string {
	return hash(stripPatchMetadata(content))
}

// extractCommitMessage extracts the commit subject and body from a patch file.
// Returns the full commit message (subject + optional body).
func extractCommitMessage(content string) string {
	content = strings.ReplaceAll(content, "\r\n", "\n")
	// Extract subject. A subject longer than about 78 characters is folded by
	// "git format-patch" onto continuation lines in the RFC 2822 style, where
	// the break replaces a space and the continuation line begins with the space
	// that was there. Those are unfolded back into one line before the result is
	// used as a commit subject. Exporting a commit whose subject stopped at the
	// fold would rename the patch file and leave the series permanently out of
	// sync with itself, re-exporting on every build.
	subject := ""
	if idx := strings.Index(content, "Subject: "); idx >= 0 {
		rest := content[idx+len("Subject: "):]
		for {
			end := strings.Index(rest, "\n")
			if end < 0 {
				subject += rest
				break
			}
			subject += rest[:end]
			rest = rest[end+1:]
			// A continuation line starts with whitespace; anything else ends
			// the header, including the blank line before the body.
			if !strings.HasPrefix(rest, " ") && !strings.HasPrefix(rest, "\t") {
				break
			}
		}
	}
	if subject == "" {
		return "patch"
	}
	// Strip [PATCH N/M] prefix if still present
	if rePatchSubject.MatchString("Subject: " + subject) {
		subject = rePatchSubject.ReplaceAllString("Subject: "+subject, "Subject: ")
		subject = strings.TrimPrefix(subject, "Subject: ")
	}

	// Extract body (between blank line after headers and the "---" separator)
	body := ""
	if sepIdx := strings.Index(content, "\n---\n"); sepIdx >= 0 {
		// Find the blank line that separates headers from body
		headerEnd := strings.Index(content, "\n\n")
		if headerEnd >= 0 && headerEnd+2 < sepIdx {
			body = strings.TrimSpace(content[headerEnd+2 : sepIdx])
		}
	}

	if body != "" {
		return subject + "\n\n" + body
	}
	return subject
}

// readPatchDir reads *.patch files from a directory and returns their paths in
// sorted order. Returns (nil, nil) if the directory does not exist.
func readPatchDir(dir string) ([]string, error) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var patches []string
	for _, e := range entries {
		if !e.IsDir() && strings.HasSuffix(e.Name(), ".patch") {
			patches = append(patches, path.Join(dir, e.Name()))
		}
	}
	sort.Strings(patches)
	return patches, nil
}

// readPatches reads all *.patch files from a directory and returns them as
// patchFile values. Returns (nil, nil) if the directory does not exist.
func readPatches(dir string) ([]patchFile, error) {
	paths, err := readPatchDir(dir)
	if err != nil {
		return nil, err
	}
	patches := make([]patchFile, len(paths))
	for i, p := range paths {
		data, err := os.ReadFile(p)
		if err != nil {
			return nil, fmt.Errorf("failed to read patch file '%v': %w", p, err)
		}
		patches[i] = patchFile{name: filepath.Base(p), content: string(data)}
	}
	return patches, nil
}

// loadPatchCache loads the per-patch cache from a JSON file.
// Returns nil if the file does not exist.
func loadPatchCache(cachePath string) ([]PatchCacheEntry, error) {
	data, err := os.ReadFile(cachePath)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, fmt.Errorf("failed to read patch cache '%v': %w", cachePath, err)
	}
	var entries []PatchCacheEntry
	if err := json.Unmarshal(data, &entries); err != nil {
		return nil, fmt.Errorf("failed to parse patch cache '%v': %w", cachePath, err)
	}
	return entries, nil
}

// savePatchCache writes per-patch cache entries to a JSON file.
func savePatchCache(cachePath string, entries []PatchCacheEntry) error {
	data, err := json.MarshalIndent(entries, "", "  ")
	if err != nil {
		return fmt.Errorf("failed to marshal patch cache: %w", err)
	}
	if err := os.WriteFile(cachePath, data, 0666); err != nil {
		return fmt.Errorf("failed to write patch cache '%v': %w", cachePath, err)
	}
	return nil
}

// recurses the string fields of the structure pointed to by structurePtr,
// expanding all ${blah} substrings with the values of fields with given tag.
func expandAllFields(structurePtr any) error {
	structure := reflect.ValueOf(structurePtr).Elem()
	replacements := structToMap(structure.Interface())
	for i, n := 0, structure.NumField(); i < n; i++ {
		value := structure.Field(i).String()
		for {
			expanded, err := expand(value, replacements)
			if err != nil {
				return err
			}
			if expanded == value {
				break
			}
			value = expanded
		}
		structure.Field(i).SetString(value)
	}
	return nil
}

// transforms a structure of string fields into a map of field-name to field-value.
func structToMap(structure any) map[string]string {
	s := reflect.ValueOf(structure)
	out := map[string]string{}
	for i, n := 0, s.NumField(); i < n; i++ {
		out[s.Type().Field(i).Name] = s.Field(i).String()
	}
	return out
}

var reToken = regexp.MustCompile(`\${(\w+)}`)

// returns a string expansion, replacing all ${blah} substrings with the string
// value in the replacements map.
func expand(str string, replacements map[string]string) (string, error) {
	var err error
	for err == nil {
		expanded := reToken.ReplaceAllStringFunc(str, func(key string) string {
			key = key[2 : len(key)-1]
			replacement, ok := replacements[key]
			if !ok {
				err = fmt.Errorf("replacements does not have a field with name '%v'", key)
				return ""
			}
			return replacement
		})
		if expanded == str {
			break
		}
		str = expanded
	}
	if err != nil {
		return "", err
	}
	return str, nil
}

// expands all the strings by calling expand(s, replacements) on each string in
// strings, returning the expanded string list.
func expandList(strings []string, replacements map[string]string) ([]string, error) {
	out := make([]string, len(strings))
	for i := range strings {
		replaced, err := expand(strings[i], replacements)
		if err != nil {
			return nil, err
		}
		out[i] = replaced
	}
	return out, nil
}

// An implementation of io.Writer that makes concurrent writes to the underlying writer, safe.
type ConcurrentWriter struct {
	w io.Writer
	m sync.Mutex
}

func (c *ConcurrentWriter) Write(p []byte) (n int, err error) {
	c.m.Lock()
	defer c.m.Unlock()
	return c.w.Write(p)
}

// enginePythonBin returns the engine's Python folder for platform, at the version
// Engine/Source/ThirdParty/Python3/PythonVersions.txt selects (DEFAULT_<platform>,
// else DEFAULT; a DIR_ of "." is the unversioned folder). Never build a Python3
// path by hand: CheckPythonVersions.py fails a consumer that does.
func enginePythonBin(projectRoot, platform string) (string, error) {
	versionsFile := path.Join(projectRoot, "Engine/Source/ThirdParty/Python3/PythonVersions.txt")
	data, err := os.ReadFile(versionsFile)
	if err != nil {
		return "", fmt.Errorf("failed to read %s: %v", versionsFile, err)
	}
	values := map[string]string{}
	for _, line := range strings.Split(string(data), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		if key, value, found := strings.Cut(line, "="); found {
			values[key] = value
		}
	}
	version := values["DEFAULT_"+platform]
	if version == "" {
		version = values["DEFAULT"]
	}
	dir, ok := values["DIR_"+version]
	if !ok {
		return "", fmt.Errorf("%s doesn't list a folder for Python %q", versionsFile, version)
	}
	pythonRoot := path.Join(projectRoot, "Engine/Binaries/ThirdParty/Python3")
	if dir == "." {
		return path.Join(pythonRoot, platform), nil
	}
	return path.Join(pythonRoot, dir, platform), nil
}
