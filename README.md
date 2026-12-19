> [!NOTE]
> **This is an unofficial fork of Unreal Engine 6. It allows game development on Linux hosts that wish to target Windows (cross-compile) and Linux (native compilation) machines.** It isn't affiliated with or supported by Epic Games. It follows Epic's `ue6-main`, and Epic's own README starts below this section.
>
> Build, cook and package a Windows game from a Linux PC, without a Windows machine, a virtual machine or Wine.
>
> **Limits**
> - Linux x64 hosts only.
>   - Building and packaging games on non-Linux hosts is untested.
> - DirectX 12 with Shader Model 6 only.
>   - DirectX 11 and Shader Model 5 need a compiler that only runs on Windows.
> - ISPC 1.32.0 instead of Epic's 1.24.0, for both Windows and Linux x64 builds.
>   - Epic's copy for Linux can't build for Windows. Physics and animation functions that we ran with both versions gave identical results, but Epic doesn't test Unreal with this one.
>
> **Setup**
> 1. Follow Epic's [Linux steps](#linux) to clone this repository.
> 2. Run `./Setup.sh` to download the engine's files and compiler.
> 3. Run `./SetupWin64.sh`. It asks you to accept Microsoft's license terms, then downloads the Windows SDK and MSVC files. Those are Microsoft's files, and they aren't part of this repository. It also unpacks ISPC.
> 4. Run `./GenerateProjectFiles.sh`, then `make`, to build the Unreal Editor.
> 5. Run `Engine/Binaries/Linux/UnrealEditor` to start it.
>
> **Package a game**
>
> In the editor, choose **Platforms > Windows > Package Project** and pick an output folder. Or do the same from a terminal:
> ```
> Engine/Build/BatchFiles/RunUAT.sh BuildCookRun -project=/path/to/MyGame.uproject -platform=Win64 -clientconfig=Development -build -cook -stage -pak -prereqs -archive -archivedirectory=/path/to/output
> ```
> The first time takes a while, because it compiles the Unreal Engine for Windows too. The game is in the `Windows` folder of the output directory.
>
> Players start `MyGame.exe` in the top folder of the package. It offers to install the Visual C++ runtime if the PC doesn't have it.
>
> To give the game and its launcher your own icon, save it as `Build/Windows/Application.ico` in your project. Otherwise they use the default Unreal icon.

Unreal Engine
=============

Unreal&reg; Engine, Copyright 1998 - 2026, Epic Games, Inc. All rights reserved.

Welcome to the Unreal Engine source code!

> [!IMPORTANT]
> UE 5.9 introduced a new EULA that will govern this and subsequent releases. Depending on how you use Unreal Engine, you may be obligated to pay Epic either royalty payments, or seat subscription fees, or a combination. Please review the [EULA here](https://www.unrealengine.com/eula), or in [LICENSE.txt](LICENSE.txt) in the root of this repository, and make sure you understand how it applies to you. By downloading or using UE 5.9 or later, or by otherwise indicating your acceptance of the EULA, you are agreeing to be bound by its terms. If you do not or cannot agree to the terms of the EULA, please do not download or use Unreal Engine 5.9 or later. 

With the code in this repository, you can build the Unreal Editor for Windows, Mac, and Linux; compile Unreal Engine games for a variety of target platforms, including desktop, consoles, mobile, and embedded devices; and build tools like Unreal Lightmass and Unreal Frontend. Modify the code in any way you can imagine, and share your changes with others as the EULA allows!

We have a vast amount of [official documentation](https://dev.epicgames.com/documentation/unreal-engine) available for the engine. If you're looking for the answer to something, you may want to start in one of these places:

*   [Programming with C++ in Unreal Engine](https://dev.epicgames.com/documentation/unreal-engine/programming-with-cplusplus-in-unreal-engine)
*   [Development Setup](https://dev.epicgames.com/documentation/unreal-engine/setting-up-your-development-environment-for-cplusplus-in-unreal-engine)
*   [Working with the GitHub source code distribution](https://dev.epicgames.com/documentation/unreal-engine/downloading-source-code-in-unreal-engine)
*   [Unreal Engine C++ API Reference](https://dev.epicgames.com/documentation/unreal-engine/API)

If you need more, just ask! Many Epic developers read the [Discussion](https://forums.unrealengine.com/latest?exclude_tag=question) and [Q&A](https://forums.unrealengine.com/tag/question) forums on the [Epic Games Dev Community](https://dev.epicgames.com/community/) site, and we're proud to be part of a well-meaning, friendly, and welcoming community of thousands.


Branches
--------

We publish source for the engine in several branches:

*   Numbered branches identify past and upcoming official releases, and the **[release](../../tree/release)** branch always reflects the current official release. These are extensively tested by our QA team, so they make a great starting point for learning Unreal Engine and for making your own games. We work hard to make releases stable and reliable, and aim to publish a new release every few months.

*   Most active development on UE6 happens in the **[ue6-main](../../tree/ue6-main)** branch. This branch reflects the cutting edge of the engine and may be buggy - it may not even compile. We make it available for battle-hardened developers eager to test new features or work in lock-step with us.

    If you choose to work in this branch, be aware that it is likely to be **ahead** of the branches for the current official release and the next upcoming release. Therefore, content and code that you create to work with the ue6-main branch may not be compatible with public releases until we create a new branch directly from ue6-main for a future official release.

*   The **[ue5-main](../../tree/ue5-main)** branch is the equivalent of ue6-main for Unreal Engine 5, where UE5 development continues. Like ue6-main, it's not subject to as much testing as release branches.

*   Branches whose names contain `dev`, `staging`, and `test` are typically for internal Epic processes, and are rarely useful for end users.

Other short-lived branches may pop-up from time to time as we stabilize new releases or hotfixes.


Getting up and running
----------------------

The steps below take you through cloning the repository, then compiling and running the editor yourself:

### Windows

1.  Install **[GitHub Desktop for Windows](https://github.com/apps/desktop)** then **[clone our repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository)**. 

    Other options:

    -   To use Git from the command line, see the [Setting up Git](https://docs.github.com/en/get-started/git-basics/set-up-git) and [Cloning a repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository) articles.

    -   If you'd prefer not to use Git, you can get the source with **Download ZIP** from the green **Code** button. Note that the zip utility built in to Windows marks the contents of .zip files downloaded from the Internet as unsafe to execute, so right-click the .zip file and select **Properties...** and **Unblock** before decompressing it.

1.  Install **Visual Studio 2026**.

    All desktop editions of Visual Studio 2026 can build UE6, including [Visual Studio Community](https://visualstudio.microsoft.com/vs/community/), which is free for small teams and individual developers. UE6 needs the **MSVC v14.50** build tools, which are an optional component in Visual Studio 2026.

    To install the correct components for UE6 development, please see [Setting Up Visual Studio](https://dev.epicgames.com/documentation/unreal-engine/setting-up-visual-studio-development-environment-for-cplusplus-projects-in-unreal-engine). Visual Studio offers to install any that are missing when you open a generated solution.

1.  Open your source folder in Windows Explorer and run **Setup.bat**. This will download binary content for the engine, install prerequisites, and set up Unreal file associations.

    On Windows, a warning from SmartScreen may appear. Click **More info**, then **Run anyway** to continue.

    Setup downloads about 32 GiB of engine binaries, which may take some time to complete, and unpacks them to about 90 GiB. If you cloned the repository with Git, Setup keeps that downloaded copy in the .git folder, so allow about 130 GiB in total for the clone and the binaries. Subsequent runs will be much faster, as they only download new and updated content.

1.  Run **GenerateProjectFiles.bat** to create project files for the engine. It should take less than a minute to complete.  

1.  Load the project into Visual Studio by double-clicking the new **UE.sln** file.

1.  Set your solution configuration to **Development Editor** and your solution platform to **Win64**, then right click the **UE** project and select **Build**. It may take anywhere between 10 and 40 minutes to finish compiling, depending on your system specs.

1.  After compiling finishes, you can run the editor from Visual Studio by setting your startup project to **UE** and pressing **F5** to start debugging.


### Mac

1.  Install **[GitHub Desktop for Mac](https://github.com/apps/desktop)** then **[clone our repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository)**. 

    Other options:

    -   To use Git from the Terminal, see the [Setting up Git](https://docs.github.com/en/get-started/git-basics/set-up-git) and [Cloning a repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository) articles.

    -   If you'd prefer not to use Git, use **Download ZIP** from the green **Code** button to get the source directly.

1.  Install Xcode, using a version within the range that `MinVersion` and `MaxVersion` in [Engine/Config/Apple/Apple_SDK.json](Engine/Config/Apple/Apple_SDK.json) set for this branch. The editor requires macOS 15 or later.

    The [Mac App Store](https://apps.apple.com/us/app/xcode/id497799835) only offers the latest version of Xcode. If that's outside the range, download a supported version from Apple's [More Downloads](https://developer.apple.com/download/all/?q=Xcode) page instead. You need to sign in with an Apple Account, but you don't need an Apple Developer Program membership.

    Xcode installs the Metal Toolchain separately, and the editor won't start without it. Install it from **Xcode > Settings > Components**, or by running `xcodebuild -downloadComponent MetalToolchain` in Terminal.

1.  Open your source folder in Finder and double-click **Setup.command** to download binary content for the engine. You can close the Terminal window afterwards.

    If you downloaded the source as a .zip file, macOS quarantines the extracted files, and won't open **Setup.command** or **GenerateProjectFiles.command** because they aren't digitally signed. To work around this, open Terminal and run `xattr -dr com.apple.quarantine` followed by the path to your source folder, then try again.

1.  In the same folder, double-click **GenerateProjectFiles.command**. It should take less than a minute to complete.  

1.  Load the project into Xcode by double-clicking the **UE (Mac).xcworkspace** file. Select the **UnrealEditor** scheme and the **My Mac** destination in the toolbar, then select the **Product > Build** menu item. Compiling may take anywhere between 15 and 40 minutes, depending on your system specs.

1.  After compiling finishes, select the **Product > Run** menu item to load the editor.


### Linux

1.  Install a **[visual Git client](https://git-scm.com/download/gui/linux)**, then **[clone our repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository)**.

    Other options:
    
    -   To use Git from the command line instead, see the [Setting up Git](https://docs.github.com/en/get-started/git-basics/set-up-git) and [Cloning a repository](https://docs.github.com/en/repositories/creating-and-managing-repositories/cloning-a-repository) articles.

    -   If you'd prefer not to use Git, use **Download ZIP** from the green **Code** button to get the source as a zip file.

1.  Open your source folder and run **Setup.sh**. This downloads binary content for the engine and the clang toolchain that the engine builds with. On Debian and Ubuntu based distributions, it also uses `sudo` to install the `build-essential` package if it's missing; on other distributions, make sure that `make` is installed.

1.  Both cross-compiling and native builds are supported.

    -   **Cross-compiling** is handy for Windows developers who want to package a game for Linux with minimal hassle. It requires the Linux cross-compile toolchain to be installed on Windows. The toolchain version this branch needs is the `MainVersion` in [Engine/Config/Linux/Linux_SDK.json](Engine/Config/Linux/Linux_SDK.json). See the [Linux development requirements](https://dev.epicgames.com/documentation/unreal-engine/linux-development-requirements-for-unreal-engine) in the documentation.

    -   **Native compilation:** run **GenerateProjectFiles.sh** to create a Makefile, then run `make` in the same folder to build the editor and the tools it needs. After compiling finishes, run `Engine/Binaries/Linux/UnrealEditor` to start the editor.


### Additional target platforms

*   **Android** support is downloaded by the setup script along with the rest of the engine. To build for Android, you also need Android Studio and the Android SDK and NDK versions listed in [Engine/Config/Android/Android_SDK.json](Engine/Config/Android/Android_SDK.json). Once Android Studio is installed, the **SetupAndroid** script in `Engine/Extras/Android` installs the rest. See the [Android Quick Start guide](https://dev.epicgames.com/documentation/unreal-engine/android-quick-start).

*   **iOS** development requires a Mac. Instructions are in the [iOS Quick Start guide](https://dev.epicgames.com/documentation/unreal-engine/ios-ipados-tvos-quick-start-guide-for-unreal-engine).

*   Development for consoles and other platforms with restricted access, like **Sony PlayStation**, **Microsoft Xbox**, and **Nintendo Switch**, is only possible if you have a registered developer account with those third-party vendors.

    Depending on the platform, additional documentation or guidance may be available in the [Epic Pro Support site](https://epicprosupport.epicgames.com/s/), or as a downloadable archive in the section of the [Unreal Engine Forums](https://forums.unrealengine.com/c/development-discussion/platforms/130) that is dedicated to your platform.

    If you don't have access to these resources, first register a developer account with the third party vendor. Then contact your Epic Games account manager if you have one, or fill out and submit the [Console Development Request form](https://forms.unrealengine.com/s/form-console-access-request) for Unreal Engine if you don't. Epic will contact you with a formal agreement to digitally sign. Once this is approved, you will receive instructions on how to access source code, binaries, and additional instructions for your platform.


Licensing
---------

Your access to and use of Unreal Engine on GitHub is governed by the Unreal Engine End User License Agreement (EULA), which is in [LICENSE.txt](LICENSE.txt) in the root of this repository. For the latest terms and conditions, see the license and FAQ on the [Unreal Engine download page](https://www.unrealengine.com/download). If you don't agree to the terms in the EULA, you are not permitted to access or use Unreal Engine.

Contributions
-------------

We welcome contributions to Unreal Engine development through [pull requests](../../pulls) on GitHub. You only need a [fork](https://docs.github.com/en/pull-requests/how-tos/work-with-forks/fork-a-repo) of this repository if you want to submit a pull request.

We prefer to take pull requests in our active development branches, particularly for new features. For UE6, use the **ue6-main** branch; for UE5, use the **ue5-main** branch. Please make sure that all new code adheres to the [Epic coding standards](https://dev.epicgames.com/documentation/unreal-engine/epic-cplusplus-coding-standard-for-unreal-engine).

For more information on the process and expectations, see [the documentation](https://dev.epicgames.com/documentation/unreal-engine/contributing-to-the-unreal-engine).

All contributions are governed by the terms of the EULA, including Section 5. Please read [CONTRIBUTING.md](CONTRIBUTING.md) before you submit a pull request.


Additional Notes
----------------

The first time you start the editor from a fresh source build, you may experience long load times. The engine is optimizing content for your platform and storing it in the _[derived data cache](https://dev.epicgames.com/documentation/unreal-engine/using-derived-data-cache-in-unreal-engine)_. This should only happen once.
