// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ConfigCacheIni.h"

namespace UE::MeshReduction::Private
{
	/**
	 * The reduction module name configured for one kind of reduction (static, skeletal or proxy LOD).
	 *
	 * The ini value comes first: Key in Section of Filename in Config, where Section is the section of the matching settings class
	 * (/Script/Engine.MeshSimplificationSettings and so on) and Key is the name of its console variable (r.MeshReductionModule and so on).
	 * Project Settings saves the setting under that key, because the property carries the console variable as its ConsoleVariable metadata.
	 * An empty ini value counts: it asks for any module that exists.
	 * Without an ini value, the current value of CVar, which ConsoleVariables.ini or the command line may have set.
	 *
	 * @param Config		The config cache, GConfig outside tests. Read through its synchronized queries.
	 * @param Filename		The config file in Config, GEngineIni outside tests.
	 * @param bOutFromIni	Whether the name came from the ini.
	 */
	inline FString ResolveReductionModuleName(FConfigCacheIni* Config, const FString& Filename, const TCHAR* Section, const TCHAR* Key, const IConsoleVariable& CVar, bool& bOutFromIni)
	{
		FString Name;
		bOutFromIni = Config && Config->GetString(Section, Key, Name, Filename);
		return bOutFromIni ? Name : CVar.GetString();
	}
}
