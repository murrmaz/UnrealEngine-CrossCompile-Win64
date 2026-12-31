// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AssetRegistry/IAssetRegistry.h"
#include "CollectionManagerModule.h"
#include "Containers/VersePath.h"
#include "HAL/FileManager.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "ICollectionSource.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/UObjectGlobals.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::CollectionManager::Tests
{
	/**
	 * The collections of one test, in a new folder of the automation transient folder for each share type, which the test deletes.
	 * The source has a new name for each test, so a container left by a failed cleanup does not block the next test
	 */
	class FTestCollectionSource final : public ICollectionSource
	{
	public:
		FTestCollectionSource()
			: Name(TEXT("CollectionVersePathTests_") + FGuid::NewGuid().ToString())
			, RootFolder(FPaths::Combine(FPaths::AutomationTransientDir(), Name.ToString()))
		{
			for (int32 ShareType = 0; ShareType < ECollectionShareType::CST_All; ++ShareType)
			{
				Folders[ShareType] = FPaths::Combine(RootFolder, ECollectionShareType::ToString(static_cast<ECollectionShareType::Type>(ShareType)));
			}
		}

		const FString& GetRootFolder() const
		{
			return RootFolder;
		}

		virtual FName GetName() const override
		{
			return Name;
		}

		virtual FText GetTitle() const override
		{
			return INVTEXT("Collection Verse Path Tests");
		}

		virtual const FString& GetCollectionFolder(const ECollectionShareType::Type ShareType) const override
		{
			return Folders[FMath::Clamp(static_cast<int32>(ShareType), 0, ECollectionShareType::CST_All - 1)];
		}

		virtual FString GetEditorPerProjectIni() const override
		{
			return GEditorPerProjectIni;
		}

		virtual FString GetSourceControlStatusHintFilename() const override
		{
			return GetRootFolder();
		}

		virtual TArray<FText> GetSourceControlCheckInDescription(FName CollectionName) const override
		{
			return {};
		}

	private:
		FName Name;
		FString RootFolder;
		FString Folders[ECollectionShareType::CST_All];
	};

	/** Returns the Verse path of String, which the test expects to be valid */
	UE::Core::FVersePath MakeVersePath(FStringView String)
	{
		UE::Core::FVersePath VersePath;
		UE::Core::FVersePath::TryMake(VersePath, String);
		return VersePath;
	}
}

// The test asset stays in memory: a saved asset would write a package file into the content folder of a plugin which the test does not own.
// A Verse build has no test: only the Verse path registry sends its update event, and a broadcast from a test would also reach every other listener.
// A deleted Verse class has no test, as a Verse class comes only from a Verse build. A plugin unmount has no test, as it unmounts a plugin which the test does not own.
// A deleted asset whose asset registry record stays after its garbage collection has no test, as only a saved package gives a record.
// A delete during a gather of the asset registry has no test, as a gather starts only at startup or at a plugin mount
BEGIN_DEFINE_SPEC(FCollectionVersePathSpec, "Editor.CollectionManager.VersePaths", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	TSharedPtr<UE::CollectionManager::Tests::FTestCollectionSource> Source;
	TSharedPtr<ICollectionContainer> Container;
	const FName CollectionName = TEXT("VersePaths");
	const ECollectionShareType::Type ShareType = ECollectionShareType::CST_Local;
	FString PluginAssetPackageName;
	FString PluginAssetVersePath;
	UObject* PluginAsset = nullptr;
	/** The names of the packages made by the test. The cleanup finds each package by its name, as the garbage collection can delete a package once its asset leaves it */
	TArray<FName> CreatedPackageNames;
	bool bPluginAssetCreationReported = false;

	/** Sets PluginAssetPackageName and PluginAssetVersePath to the paths of an asset in a new folder of a mounted plugin with a Verse path. Returns false when no plugin has a Verse path */
	bool FindPluginAssetPaths()
	{
		for (const TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPluginsWithContent())
		{
			if (Plugin->IsMounted() && !Plugin->GetVersePath().IsEmpty())
			{
				// An asset which an earlier test failed to delete stays in memory, so each test uses its own folder
				const FString FolderAndName = TEXT("/CollectionVersePathTests_") + FGuid::NewGuid().ToString() + TEXT("/Chair");
				PluginAssetPackageName = TEXT("/") + Plugin->GetName() + FolderAndName;
				PluginAssetVersePath = Plugin->GetVersePath() + FolderAndName;
				return true;
			}
		}
		AddInfo(TEXT("Skipped: this project mounts no plugin with content and a Verse path"));
		return false;
	}

	/** Returns a new package with the given name, which the test deletes */
	UPackage* CreateTestPackage(const FString& PackageName)
	{
		UPackage* Package = CreatePackage(*PackageName);
		CreatedPackageNames.Add(Package->GetFName());
		return Package;
	}

	/** Makes PluginAsset, an asset in memory in the package of PluginAssetPackageName. Call FindPluginAssetPaths first */
	void CreatePluginAsset()
	{
		PluginAsset = NewObject<UEnum>(CreateTestPackage(PluginAssetPackageName), TEXT("Chair"), RF_Public | RF_Standalone);
	}

	/** Tells the asset registry that PluginAsset is created, as the asset tools do after a factory makes an asset */
	void ReportPluginAssetCreation()
	{
		IAssetRegistry::GetChecked().AssetCreated(PluginAsset);
		bPluginAssetCreationReported = true;
	}

	/** Makes PluginAsset, an asset in memory in a mounted plugin with a Verse path, and reports it to the asset registry. Returns false when no plugin has a Verse path */
	bool MakePluginAsset()
	{
		if (!FindPluginAssetPaths())
		{
			return false;
		}
		CreatePluginAsset();
		ReportPluginAssetCreation();
		return true;
	}

	/** Tells the asset registry that PluginAsset is deleted, and moves it out of its package, as a delete leaves the object in memory until the next garbage collection */
	void DeletePluginAsset()
	{
		IAssetRegistry::GetChecked().AssetDeleted(PluginAsset);
		bPluginAssetCreationReported = false;
		PluginAsset->Rename(nullptr, GetTransientPackage(), REN_DontCreateRedirectors | REN_NonTransactional);
	}

	/** Removes the container and adds it again, which loads the collection from its file. Returns false when the add fails */
	bool LoadContainerAgain()
	{
		ICollectionManager& CollectionManager = FCollectionManagerModule::GetModule().Get();
		CollectionManager.RemoveCollectionContainer(Container.ToSharedRef());
		Container = CollectionManager.AddCollectionContainer(Source.ToSharedRef());
		return TestTrue(TEXT("The container is added again"), Container.IsValid());
	}

	/** Runs Check, then Done, at the next update event of the collection */
	void CheckAtNextCollectionUpdate(const FDoneDelegate& Done, TFunction<void()> Check)
	{
		const TSharedRef<FDelegateHandle> UpdatedHandle = MakeShared<FDelegateHandle>();
		*UpdatedHandle = Container->OnCollectionUpdated().AddLambda([this, Done, Check = MoveTemp(Check), UpdatedHandle](ICollectionContainer& UpdatedContainer, const FCollectionNameType& Collection)
		{
			if (Collection != FCollectionNameType(CollectionName, ShareType))
			{
				return;
			}
			Check();
			Done.Execute();
			// The remove destroys this lambda and its captures, so it runs last
			UpdatedContainer.OnCollectionUpdated().Remove(*UpdatedHandle);
		});
	}

	/** Makes the collection hold PluginAsset by its object path and by its Verse path, then runs Check, then Done, once the collection knows both paths name PluginAsset */
	void HoldBothPathsOfPluginAsset(const FDoneDelegate& Done, TFunction<void(const FSoftObjectPath& AssetPath)> Check)
	{
		if (!Container || !FindPluginAssetPaths())
		{
			Done.Execute();
			return;
		}
		// The Verse path is added before the asset exists, so the add of the object path cannot know that both paths name one asset
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ UE::CollectionManager::Tests::MakeVersePath(PluginAssetVersePath) })));
		CreatePluginAsset();
		ReportPluginAssetCreation();
		const FSoftObjectPath AssetPath(PluginAsset);
		TestTrue(TEXT("The object path is added"), Container->AddToCollection(CollectionName, ShareType, AssetPath));
		CheckAtNextCollectionUpdate(Done, [Check = MoveTemp(Check), AssetPath]()
		{
			Check(AssetPath);
		});
	}

	/** Tests that the Verse paths of the collection are the given expected Verse paths, in any order */
	void TestVersePaths(const TCHAR* What, const TArray<UE::Core::FVersePath>& Expected)
	{
		TArray<UE::Core::FVersePath> VersePaths;
		TestTrue(FString::Printf(TEXT("%s: the collection is read"), What), Container->GetVersePathsInCollection(CollectionName, ShareType, VersePaths));
		TestEqual(FString::Printf(TEXT("%s: the number of Verse paths"), What), VersePaths.Num(), Expected.Num());
		for (const UE::Core::FVersePath& VersePath : Expected)
		{
			TestTrue(FString::Printf(TEXT("%s: %s"), What, *VersePath.ToString()), VersePaths.Contains(VersePath));
		}
	}

	/** Tests that the object paths of the collection are the given expected object paths, in any order */
	void TestObjectPaths(const TCHAR* What, const TArray<FSoftObjectPath>& Expected)
	{
		TArray<FSoftObjectPath> ObjectPaths;
		TestTrue(FString::Printf(TEXT("%s: the collection is read"), What), Container->GetObjectsInCollection(CollectionName, ShareType, ObjectPaths));
		TestEqual(FString::Printf(TEXT("%s: the number of object paths"), What), ObjectPaths.Num(), Expected.Num());
		for (const FSoftObjectPath& ObjectPath : Expected)
		{
			TestTrue(FString::Printf(TEXT("%s: %s"), What, *ObjectPath.ToString()), ObjectPaths.Contains(ObjectPath));
		}
	}
END_DEFINE_SPEC(FCollectionVersePathSpec)

void FCollectionVersePathSpec::Define()
{
	using namespace UE::CollectionManager::Tests;

	BeforeEach([this]()
	{
		Source = MakeShared<FTestCollectionSource>();
		Container = FCollectionManagerModule::GetModule().Get().AddCollectionContainer(Source.ToSharedRef());
		TestTrue(TEXT("The collection is created"), Container && Container->CreateCollection(CollectionName, ShareType, ECollectionStorageMode::Static));
	});

	AfterEach([this]()
	{
		if (Container)
		{
			FCollectionManagerModule::GetModule().Get().RemoveCollectionContainer(Container.ToSharedRef());
		}
		if (Source)
		{
			IFileManager::Get().DeleteDirectory(*Source->GetRootFolder(), /*RequireExists=*/ false, /*Tree=*/ true);
		}
		if (bPluginAssetCreationReported)
		{
			IAssetRegistry::GetChecked().AssetDeleted(PluginAsset);
		}
		if (!PluginAssetPackageName.IsEmpty())
		{
			IAssetRegistry::GetChecked().RemovePath(FPackageName::GetLongPackagePath(PluginAssetPackageName));
		}
		if (PluginAsset)
		{
			PluginAsset->ClearFlags(RF_Public | RF_Standalone);
			PluginAsset->MarkAsGarbage();
		}
		for (const FName CreatedPackageName : CreatedPackageNames)
		{
			// AssetDeleted lists the package of a deleted asset as an empty package when the package holds no other asset
			IAssetRegistry::GetChecked().RemoveEmptyPackage(CreatedPackageName);
			if (UPackage* Package = FindObject<UPackage>(nullptr, *CreatedPackageName.ToString()))
			{
				Package->MarkAsGarbage();
			}
		}
		Container.Reset();
		Source.Reset();
		PluginAssetPackageName.Reset();
		PluginAssetVersePath.Reset();
		PluginAsset = nullptr;
		CreatedPackageNames.Reset();
		bPluginAssetCreationReported = false;
	});

	It("Adds Verse paths", [this]()
	{
		if (!Container)
		{
			return;
		}
		const UE::Core::FVersePath Apple = MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple"));
		const UE::Core::FVersePath Pear = MakeVersePath(TEXTVIEW("/Fruits@example.com/Pear"));
		int32 NumAdded = 0;
		TestTrue(TEXT("The add succeeds"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ Apple, Pear }), &NumAdded));
		TestEqual(TEXT("Each Verse path is added"), NumAdded, 2);
		TestVersePaths(TEXT("The Verse paths of the collection"), { Apple, Pear });
	});

	It("Gives an error for an add of a Verse path which the collection holds", [this]()
	{
		if (!Container)
		{
			return;
		}
		const UE::Core::FVersePath Apple = MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple"));
		TestTrue(TEXT("The first add succeeds"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ Apple })));
		FText Error;
		TestFalse(TEXT("The second add fails"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ Apple }), nullptr, &Error));
		TestFalse(TEXT("The second add gives an error"), Error.IsEmpty());
		TestVersePaths(TEXT("The Verse path once"), { Apple });
	});

	It("Removes a Verse path", [this]()
	{
		if (!Container)
		{
			return;
		}
		const UE::Core::FVersePath Apple = MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple"));
		const UE::Core::FVersePath Pear = MakeVersePath(TEXTVIEW("/Fruits@example.com/Pear"));
		TestTrue(TEXT("The add succeeds"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ Apple, Pear })));
		int32 NumRemoved = 0;
		TestTrue(TEXT("The remove succeeds"), Container->RemoveFromCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ Apple }), &NumRemoved));
		TestEqual(TEXT("One Verse path is removed"), NumRemoved, 1);
		TestVersePaths(TEXT("The Verse path which stays"), { Pear });
	});

	It("Writes a Verse path after the verse prefix", [this]()
	{
		if (!Container)
		{
			return;
		}
		Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple")) }));
		FString FileText;
		TestTrue(TEXT("The collection file is read"), FFileHelper::LoadFileToString(FileText, *FPaths::Combine(Source->GetCollectionFolder(ShareType), CollectionName.ToString() + TEXT(".collection"))));
		TArray<FString> Lines;
		FileText.ParseIntoArrayLines(Lines);
		TestTrue(TEXT("The file holds the Verse path after the prefix"), Lines.ContainsByPredicate([](const FString& Line) { return Line.Equals(TEXT("verse:/Fruits@example.com/Apple"), ESearchCase::CaseSensitive); }));
	});

	It("Loads the Verse paths of a collection again from its file", [this]()
	{
		if (!Container)
		{
			return;
		}
		const UE::Core::FVersePath Apple = MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple"));
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ Apple })));
		TestTrue(TEXT("The object path is added"), Container->AddToCollection(CollectionName, ShareType, FSoftObjectPath(TEXT("/Game/Meshes/Chair.Chair"))));
		if (LoadContainerAgain())
		{
			TestVersePaths(TEXT("The Verse path"), { Apple });
		}
	});

	It("Loads the object paths of a collection with Verse paths again from its file", [this]()
	{
		if (!Container)
		{
			return;
		}
		const FSoftObjectPath AssetPath(TEXT("/Game/Meshes/Chair.Chair"));
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple")) })));
		TestTrue(TEXT("The object path is added"), Container->AddToCollection(CollectionName, ShareType, AssetPath));
		if (LoadContainerAgain())
		{
			TestObjectPaths(TEXT("The object path"), { AssetPath });
		}
	});

	It("Skips a Verse path with no asset in the object paths", [this]()
	{
		if (!Container)
		{
			return;
		}
		const FSoftObjectPath AssetPath(TEXT("/Game/CollectionVersePathTests/Chair.Chair"));
		TestTrue(TEXT("The asset is added"), Container->AddToCollection(CollectionName, ShareType, AssetPath));
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(TEXTVIEW("/Fruits@example.com/Apple")) })));
		TestObjectPaths(TEXT("Only the object path"), { AssetPath });
		TArray<FSoftObjectPath> AssetPaths;
		Container->GetAssetsInCollection(CollectionName, ShareType, AssetPaths);
		TestEqual(TEXT("Only the asset: the number of assets"), AssetPaths.Num(), 1);
		TestTrue(TEXT("Only the asset"), AssetPaths.Contains(AssetPath));
	});

	It("Lists the object path of an asset right after an add by its Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		TestObjectPaths(TEXT("The object path of the asset"), { FSoftObjectPath(PluginAsset) });
	});

	LatentIt("Lists the object path of an asset created after the add of its Verse path", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		if (!Container || !FindPluginAssetPaths())
		{
			Done.Execute();
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		TestObjectPaths(TEXT("No object path before the asset exists"), {});
		CreatePluginAsset();
		const FSoftObjectPath AssetPath(PluginAsset);
		CheckAtNextCollectionUpdate(Done, [this, AssetPath]()
		{
			TestObjectPaths(TEXT("The object path of the new asset"), { AssetPath });
		});
		ReportPluginAssetCreation();
	});

	LatentIt("Sends an update event when the asset registry adds an asset held by its object path", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		if (!Container || !FindPluginAssetPaths())
		{
			Done.Execute();
			return;
		}
		// The asset exists in memory before the asset registry has it, as after a factory makes an asset
		CreatePluginAsset();
		TestTrue(TEXT("The object path is added"), Container->AddToCollection(CollectionName, ShareType, FSoftObjectPath(PluginAsset)));
		CheckAtNextCollectionUpdate(Done, [this]()
		{
			TestVersePaths(TEXT("The Verse path of the new asset"), { MakeVersePath(PluginAssetVersePath) });
		});
		ReportPluginAssetCreation();
	});

	LatentIt("Lists the object path of the asset of a Verse path loaded from the collection file", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		if (!Container || !MakePluginAsset())
		{
			Done.Execute();
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		if (!LoadContainerAgain())
		{
			Done.Execute();
			return;
		}
		const FSoftObjectPath AssetPath(PluginAsset);
		CheckAtNextCollectionUpdate(Done, [this, AssetPath]()
		{
			TestObjectPaths(TEXT("The object path of the asset"), { AssetPath });
		});
	});

	LatentIt("Drops the object path of a deleted asset held by its Verse path", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		if (!Container || !MakePluginAsset())
		{
			Done.Execute();
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		TestObjectPaths(TEXT("The object path before the delete"), { FSoftObjectPath(PluginAsset) });
		CheckAtNextCollectionUpdate(Done, [this]()
		{
			TestObjectPaths(TEXT("No object path after the delete"), {});
		});
		DeletePluginAsset();
	});

	It("Lists the Verse path of an asset held by its object path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The asset is added"), Container->AddToCollection(CollectionName, ShareType, FSoftObjectPath(PluginAsset)));
		TestVersePaths(TEXT("The Verse path of the asset"), { MakeVersePath(PluginAssetVersePath) });
	});

	It("Finds a collection which holds an asset by its Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		TArray<FName> CollectionNames;
		Container->GetCollectionsContainingObject(FSoftObjectPath(PluginAsset), ShareType, CollectionNames);
		TestEqual(TEXT("One collection holds the object path of the asset"), CollectionNames.Num(), 1);
		TestTrue(TEXT("The collection holds the object path of the asset"), CollectionNames.Contains(CollectionName));
	});

	It("Finds the collections of each asset held by its Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		const FSoftObjectPath AssetPath(PluginAsset);
		TMap<FCollectionNameType, TArray<FSoftObjectPath>> CollectionsAndAssets;
		Container->GetCollectionsContainingObjects({ AssetPath }, CollectionsAndAssets);
		TestEqual(TEXT("One collection holds the asset"), CollectionsAndAssets.Num(), 1);
		const TArray<FSoftObjectPath>* AssetPaths = CollectionsAndAssets.Find(FCollectionNameType(CollectionName, ShareType));
		TestTrue(TEXT("The collection holds the object path of the asset"), AssetPaths && AssetPaths->Num() == 1 && AssetPaths->Contains(AssetPath));
	});

	It("Tells that an asset held by its Verse path is in the collection", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		TestTrue(TEXT("The asset is in the collection"), Container->IsObjectInCollection(FSoftObjectPath(PluginAsset), CollectionName, ShareType));
	});

	It("Sends the object path of the asset in the add event of its Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TArray<FSoftObjectPath> SentObjectPaths;
		const FDelegateHandle AddedHandle = Container->OnAssetsAddedToCollection().AddLambda([&SentObjectPaths](ICollectionContainer&, const FCollectionNameType&, TConstArrayView<FSoftObjectPath> ObjectPaths)
		{
			SentObjectPaths.Append(ObjectPaths);
		});
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		Container->OnAssetsAddedToCollection().Remove(AddedHandle);
		TestEqual(TEXT("The event sends one object path"), SentObjectPaths.Num(), 1);
		TestTrue(TEXT("The event sends the object path of the asset"), SentObjectPaths.Contains(FSoftObjectPath(PluginAsset)));
	});

	It("Skips the add of an object path when the collection holds the asset by its Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		int32 NumAdded = 0;
		TestFalse(TEXT("The add of the object path fails"), Container->AddToCollection(CollectionName, ShareType, TArray<FSoftObjectPath>({ FSoftObjectPath(PluginAsset) }), &NumAdded));
		TestEqual(TEXT("The object path is not added"), NumAdded, 0);
	});

	It("Skips the add of a Verse path when the collection holds the asset by its object path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The asset is added"), Container->AddToCollection(CollectionName, ShareType, FSoftObjectPath(PluginAsset)));
		int32 NumAdded = 0;
		TestFalse(TEXT("The add of the Verse path fails"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) }), &NumAdded));
		TestEqual(TEXT("The Verse path is not added"), NumAdded, 0);
	});

	It("Removes an asset held by its Verse path through its object path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		int32 NumRemoved = 0;
		TestTrue(TEXT("The remove of the object path succeeds"), Container->RemoveFromCollection(CollectionName, ShareType, TArray<FSoftObjectPath>({ FSoftObjectPath(PluginAsset) }), &NumRemoved));
		TestEqual(TEXT("One item is removed"), NumRemoved, 1);
		TestVersePaths(TEXT("No Verse path stays"), {});
		TestObjectPaths(TEXT("No object path stays"), {});
	});

	It("Removes an asset held by its object path through its Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The asset is added"), Container->AddToCollection(CollectionName, ShareType, FSoftObjectPath(PluginAsset)));
		int32 NumRemoved = 0;
		TestTrue(TEXT("The remove of the Verse path succeeds"), Container->RemoveFromCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) }), &NumRemoved));
		TestEqual(TEXT("One item is removed"), NumRemoved, 1);
		TestVersePaths(TEXT("No Verse path stays"), {});
		TestObjectPaths(TEXT("No object path stays"), {});
	});

	It("Replaces the Verse path of a renamed asset in its collection", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		const FSoftObjectPath OldAssetPath(PluginAsset);
		PluginAsset->Rename(TEXT("Stool"), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
		FCollectionManagerModule::GetModule().Get().HandleObjectRenamed(OldAssetPath, FSoftObjectPath(PluginAsset));
		TestVersePaths(TEXT("The Verse path of the new name"), { MakeVersePath(PluginAssetVersePath.LeftChop(FStringView(TEXT("Chair")).Len()) + TEXT("Stool")) });
	});

	It("Saves the new Verse path of a renamed asset to the collection file", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		const FSoftObjectPath OldAssetPath(PluginAsset);
		PluginAsset->Rename(TEXT("Stool"), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
		FCollectionManagerModule::GetModule().Get().HandleObjectRenamed(OldAssetPath, FSoftObjectPath(PluginAsset));
		if (LoadContainerAgain())
		{
			TestVersePaths(TEXT("The Verse path of the new name, loaded from the file"), { MakeVersePath(PluginAssetVersePath.LeftChop(FStringView(TEXT("Chair")).Len()) + TEXT("Stool")) });
		}
	});

	It("Replaces the Verse path of an asset created and renamed before the next tick", [this]()
	{
		if (!Container || !FindPluginAssetPaths())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		CreatePluginAsset();
		ReportPluginAssetCreation();
		const FSoftObjectPath OldAssetPath(PluginAsset);
		PluginAsset->Rename(TEXT("Stool"), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
		FCollectionManagerModule::GetModule().Get().HandleObjectRenamed(OldAssetPath, FSoftObjectPath(PluginAsset));
		TestVersePaths(TEXT("The Verse path of the new name"), { MakeVersePath(PluginAssetVersePath.LeftChop(FStringView(TEXT("Chair")).Len()) + TEXT("Stool")) });
	});

	It("Replaces the Verse path of an asset renamed before the next tick after the load of its collection", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		if (!LoadContainerAgain())
		{
			return;
		}
		const FSoftObjectPath OldAssetPath(PluginAsset);
		PluginAsset->Rename(TEXT("Stool"), nullptr, REN_DontCreateRedirectors | REN_NonTransactional);
		FCollectionManagerModule::GetModule().Get().HandleObjectRenamed(OldAssetPath, FSoftObjectPath(PluginAsset));
		TestVersePaths(TEXT("The Verse path of the new name"), { MakeVersePath(PluginAssetVersePath.LeftChop(FStringView(TEXT("Chair")).Len()) + TEXT("Stool")) });
	});

	It("Removes the Verse path of a deleted asset from its collection", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		DeletePluginAsset();
		TestVersePaths(TEXT("No Verse path stays"), {});
	});

	It("Removes the Verse path of a deleted asset whose package holds another asset", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		// The other asset keeps the package out of the empty packages of the asset registry, so only the object path of the deleted asset tells it apart
		UEnum* OtherAsset = NewObject<UEnum>(PluginAsset->GetPackage(), TEXT("Table"), RF_Public | RF_Standalone);
		IAssetRegistry::GetChecked().AssetCreated(OtherAsset);
		ON_SCOPE_EXIT
		{
			IAssetRegistry::GetChecked().AssetDeleted(OtherAsset);
			OtherAsset->ClearFlags(RF_Public | RF_Standalone);
			OtherAsset->MarkAsGarbage();
		};
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		DeletePluginAsset();
		TestFalse(TEXT("The package is not in the empty packages"), IAssetRegistry::GetChecked().GetCachedEmptyPackagesCopy().Contains(FName(PluginAssetPackageName)));
		TestVersePaths(TEXT("No Verse path stays"), {});
	});

	It("Keeps a renamed asset by its object path when its new path has no Verse path", [this]()
	{
		if (!Container || !MakePluginAsset())
		{
			return;
		}
		TestTrue(TEXT("The Verse path is added"), Container->AddToCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
		const FSoftObjectPath OldAssetPath(PluginAsset);
		// The content of the engine belongs to no plugin, so it has no Verse path
		UPackage* EnginePackage = CreateTestPackage(TEXT("/Engine/CollectionVersePathTests_") + FGuid::NewGuid().ToString() + TEXT("/Stool"));
		PluginAsset->Rename(TEXT("Stool"), EnginePackage, REN_DontCreateRedirectors | REN_NonTransactional);
		const FSoftObjectPath NewAssetPath(PluginAsset);
		FCollectionManagerModule::GetModule().Get().HandleObjectRenamed(OldAssetPath, NewAssetPath);
		TestVersePaths(TEXT("No Verse path"), {});
		TestObjectPaths(TEXT("The new object path"), { NewAssetPath });
	});

	LatentIt("Lists the object path once for an asset held by both of its paths", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		HoldBothPathsOfPluginAsset(Done, [this](const FSoftObjectPath& AssetPath)
		{
			TestObjectPaths(TEXT("The object path once"), { AssetPath });
		});
	});

	LatentIt("Lists the Verse path once for an asset held by both of its paths", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		HoldBothPathsOfPluginAsset(Done, [this](const FSoftObjectPath&)
		{
			TestVersePaths(TEXT("The Verse path once"), { MakeVersePath(PluginAssetVersePath) });
		});
	});

	LatentIt("Counts an asset held by both of its paths once in the item count", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		HoldBothPathsOfPluginAsset(Done, [this](const FSoftObjectPath&)
		{
			FCollectionStatusInfo StatusInfo;
			Container->GetCollectionStatusInfo(CollectionName, ShareType, StatusInfo);
			TestEqual(TEXT("The item count"), StatusInfo.NumObjects, 1);
		});
	});

	LatentIt("Removes each path of an asset held by both of its paths", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		HoldBothPathsOfPluginAsset(Done, [this](const FSoftObjectPath&)
		{
			TestTrue(TEXT("The remove succeeds"), Container->RemoveFromCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) })));
			TestVersePaths(TEXT("No Verse path stays"), {});
			TestObjectPaths(TEXT("No object path stays"), {});
		});
	});

	LatentIt("Counts one removed item for an asset held by both of its paths", FTimespan::FromSeconds(5), [this](const FDoneDelegate& Done)
	{
		HoldBothPathsOfPluginAsset(Done, [this](const FSoftObjectPath&)
		{
			int32 NumRemoved = 0;
			Container->RemoveFromCollection(CollectionName, ShareType, TArray<UE::Core::FVersePath>({ MakeVersePath(PluginAssetVersePath) }), &NumRemoved);
			TestEqual(TEXT("The number of removed items"), NumRemoved, 1);
		});
	});
}

#endif // WITH_DEV_AUTOMATION_TESTS
