// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Delegates/Delegate.h"
#include "HAL/IConsoleManager.h"

class USkeletalMesh;
struct FSkinWeightProfileInfo;
struct FSkinWeightProfilesData;

#define UE_API ENGINE_API

extern UE_API int32 GSkinWeightProfilesLoadByDefaultMode;
extern UE_API int32 GSkinWeightProfilesDefaultLODOverride;
extern int32 GSkinWeightProfilesAllowedFromLOD;

extern UE_API FAutoConsoleVariableRef CVarSkinWeightsLoadByDefaultMode;
extern UE_API FAutoConsoleVariableRef CVarSkinWeightProfilesDefaultLODOverride;

/**
 * A skeletal mesh can mark one of its skin weight profiles as the default from some LOD on. This decides, from the console
 * variables above, whether that profile replaces the skin weights of a LOD.
 */
class FSkinWeightProfileDefaults
{
public:
	DECLARE_DELEGATE_RetVal_ThreeParams(int32 /** Index into Profiles ArrayView */, FOnPickOverrideSkinWeightProfile, const USkeletalMesh* /** Skeletal Mesh to pick the profile for */, const TArrayView<const FSkinWeightProfileInfo> /** Available skin weight profiles to pick from */, int32 /** LOD Index */);

	/** Lets a game pick the profile that OverrideBaseBuffer uses. */
	static UE_API FOnPickOverrideSkinWeightProfile OnPickOverrideSkinWeightProfile;

	/** The first profile that is the default for this LOD, or INDEX_NONE. */
	static int32 FindDefaultProfile(TConstArrayView<FSkinWeightProfileInfo> Profiles, int32 LODIndex);

#if !WITH_EDITOR
	/** While the mesh loads: writes the weights of the default profile into the LOD's own skin weights, if the mode is static. */
	static void OverrideBaseBuffer(const USkeletalMesh& Mesh, FSkinWeightProfilesData& ProfilesData, int32 LODIndex);
#endif

	/**
	 * If the mode is dynamic, makes the LOD use a separate buffer with the weights of the default profile.
	 * @param bSerialization	The mesh is loading, so the buffer is made now. Otherwise the profile manager is asked for it.
	 */
	static void SetDynamicProfile(USkeletalMesh& Mesh, FSkinWeightProfilesData& ProfilesData, int32 LODIndex, bool bSerialization = false);

	/** Makes the LOD use its own skin weights again. */
	static void ClearDynamicProfile(const USkeletalMesh& Mesh, FSkinWeightProfilesData& ProfilesData);
};

#undef UE_API
