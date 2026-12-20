// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UbaTest.h"
#include "UbaTestObjectFile.h"
#include "UbaElf.h"
#include "UbaFileAccessor.h"
#include "UbaHash.h"
#include "UbaObjectFile.h"

namespace uba
{
	UBA_DEFINE_TEST_GROUP(ObjectFile, 8);

	Vector<u8> MakeDirectiveObj(const char* directives)
	{
		u32 directivesSize = u32(strlen(directives));
		u32 rawOffset = sizeof(TestCoffHeader) + sizeof(TestCoffSection);
		u32 symbolTableOffset = rawOffset + directivesSize + 1; // Terminator after the directives, the parser scans them as a C string
		Vector<u8> data;
		data.resize(symbolTableOffset + 4); // No symbols, just the size field of an empty string table

		TestCoffHeader header;
		header.sectionCount = 1;
		header.symbolTableOffset = symbolTableOffset;
		WriteTest(data, 0, header);

		TestCoffSection section;
		memcpy(section.name, ".drectve", 8);
		section.rawOffset = rawOffset;
		section.rawSize = directivesSize;
		section.flags = 0x00100A00; // IMAGE_SCN_LNK_INFO | IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_ALIGN_1BYTES
		WriteTest(data, sizeof(header), section);

		memcpy(data.data() + rawOffset, directives, directivesSize);
		u32 stringTableSize = 4;
		WriteTest(data, symbolTableOffset, stringTableSize);
		return data;
	}

	namespace
	{
		const ExportInfo* FindExport(const UnorderedExports& exports, const char* name)
		{
			auto findIt = exports.find(ToStringKeyRaw(name, strlen(name)));
			return findIt != exports.end() ? &findIt->second : nullptr;
		}

		struct ExpectedExport { const char* name; bool isData; u16 arm64ecMangle = 0; };

		bool CheckExports(LoggerWithWriter& logger, const UnorderedExports& exports, const ExpectedExport* expected, u32 expectedCount)
		{
			CHECK_TRUE(exports.size() == expectedCount);
			for (u32 i = 0; i != expectedCount; ++i)
			{
				const ExportInfo* info = FindExport(exports, expected[i].name);
				CHECK_TRUEF(info != nullptr, TC("Export %S missing"), expected[i].name);
				CHECK_TRUEF(info->symbol == expected[i].name, TC("Export %S name mismatch: %S"), expected[i].name, info->symbol.c_str());
				CHECK_TRUEF((info->isData != 0) == expected[i].isData, TC("Export %S isData mismatch: %u"), expected[i].name, u32(info->isData));
				CHECK_TRUEF(info->arm64ecMangle == expected[i].arm64ecMangle, TC("Export %S arm64ecMangle %u, expected %u"), expected[i].name, u32(info->arm64ecMangle), u32(expected[i].arm64ecMangle));
			}
			return true;
		}

		#pragma pack(push, 1)
		struct TestCoffSymbol
		{
			u32 zeroes = 0;
			u32 nameOffset = 0;
			u32 value = 0;
			u16 section = 0;
			u16 type = 0;
			u8 storageClass = 0;
			u8 auxCount = 0;
		};
		#pragma pack(pop)
		static_assert(sizeof(TestCoffSymbol) == 18);

		// Symbols and an export directive as the compilers write them for the same source in an x64 and an Arm64EC object.
		// "?Addr@@YAXXZ" is a function defined elsewhere whose address MSVC takes.
		Vector<u8> MakeArm64ECSymbolObj(u16 machine)
		{
			constexpr u8 External = 2; // IMAGE_SYM_CLASS_EXTERNAL
			constexpr u8 WeakExternal = 105; // IMAGE_SYM_CLASS_WEAK_EXTERNAL
			struct Symbol { const char* name; u16 section; u8 storageClass; u8 auxCount; u32 weakDefault = 0; }; // weakDefault is a symbol table index
			const Symbol symbols[] =
			{
				{ "#CFunc", 1, External, 0 },
				{ "?Foo@@$$hYAXH@Z", 1, External, 0 },
				{ "?Bar@@3HA", 2, External, 0 },
				{ "#__local", 1, External, 0 },
				{ "#Callee", 0, External, 0 },
				{ "__imp_?Ext@@YAXXZ", 0, External, 0 },
				{ "CFunc", 0, WeakExternal, 1, 0 },
				{ "?Addr@@$$hYAXXZ", 0, WeakExternal, 1, 10 },
				{ "?Addr@@YAXXZ", 0, WeakExternal, 1, 8 },
			};
			const char directives[] = "   /EXPORT:#CFunc,EXPORTAS,CFunc";

			constexpr u32 SectionCount = 3;
			u32 directivesOffset = sizeof(TestCoffHeader) + SectionCount * sizeof(TestCoffSection);
			u32 symbolTableOffset = directivesOffset + sizeof(directives);
			u32 symbolCount = 0;
			for (const Symbol& symbol : symbols)
				symbolCount += 1 + symbol.auxCount;
			u32 stringTableOffset = symbolTableOffset + symbolCount * sizeof(TestCoffSymbol);
			u32 stringTableSize = 4;
			for (const Symbol& symbol : symbols)
				stringTableSize += u32(strlen(symbol.name)) + 1;

			Vector<u8> data;
			data.resize(stringTableOffset + stringTableSize);

			TestCoffHeader header;
			header.machine = machine;
			header.sectionCount = SectionCount;
			header.symbolTableOffset = symbolTableOffset;
			header.symbolCount = symbolCount;
			WriteTest(data, 0, header);

			const char* sectionNames[] = { ".text", ".data", ".drectve" };
			for (u32 i = 0; i != SectionCount; ++i)
			{
				TestCoffSection section;
				memcpy(section.name, sectionNames[i], strlen(sectionNames[i]));
				if (i == 2)
				{
					section.rawOffset = directivesOffset;
					section.rawSize = sizeof(directives) - 1;
					section.flags = 0x00100A00; // IMAGE_SCN_LNK_INFO | IMAGE_SCN_LNK_REMOVE | IMAGE_SCN_ALIGN_1BYTES
				}
				WriteTest(data, sizeof(TestCoffHeader) + i * sizeof(TestCoffSection), section);
			}
			memcpy(data.data() + directivesOffset, directives, sizeof(directives));

			u32 symbolOffset = symbolTableOffset;
			u32 nameOffset = 4;
			for (const Symbol& symbol : symbols)
			{
				TestCoffSymbol coffSymbol;
				coffSymbol.nameOffset = nameOffset;
				coffSymbol.section = symbol.section;
				coffSymbol.storageClass = symbol.storageClass;
				coffSymbol.auxCount = symbol.auxCount;
				WriteTest(data, symbolOffset, coffSymbol);
				if (symbol.storageClass == WeakExternal)
					WriteTest(data, symbolOffset + sizeof(TestCoffSymbol), symbol.weakDefault); // IMAGE_AUX_SYMBOL.Sym.TagIndex
				symbolOffset += (1 + symbol.auxCount) * sizeof(TestCoffSymbol);
				u32 nameLen = u32(strlen(symbol.name)) + 1;
				memcpy(data.data() + stringTableOffset + nameOffset, symbol.name, nameLen);
				nameOffset += nameLen;
			}
			WriteTest(data, stringTableOffset, stringTableSize);
			return data;
		}

		// The members of an import lib that the parser reads, as link.exe writes them for a C function, a C++ function, a function named "aux_Func" and a data export
		Vector<u8> MakeImportLib(bool arm64ec)
		{
			Vector<u8> data;
			auto appendNames = [](Vector<u8>& member, const char* const* names, u32 count)
				{
					for (u32 i = 0; i != count; ++i)
						member.insert(member.end(), names[i], names[i] + strlen(names[i]) + 1);
				};
			auto appendMember = [&](const char* name, const Vector<u8>& member)
				{
					char header[60];
					memset(header, ' ', sizeof(header));
					memcpy(header, name, strlen(name));
					char size[11];
					snprintf(size, sizeof(size), "%u", u32(member.size()));
					memcpy(header + 48, size, strlen(size));
					memcpy(header + 58, "`\n", 2);
					data.insert(data.end(), (const u8*)header, (const u8*)header + sizeof(header));
					data.insert(data.end(), member.begin(), member.end());
					if (member.size() & 1)
						data.push_back('\n');
				};

			const char archiveStart[] = "!<arch>\n";
			data.insert(data.end(), archiveStart, archiveStart + 8);

			// Arm64EC linker members hold only the import descriptors, and the /<ECSYMBOLS>/ member holds all symbols
			const char* x64Symbols[] = { "__IMPORT_DESCRIPTOR_t", "__NULL_IMPORT_DESCRIPTOR", "\x7ft_NULL_THUNK_DATA", "?Foo@@YAXH@Z", "__imp_?Foo@@YAXH@Z", "CFunc", "__imp_CFunc", "aux_Func", "__imp_aux_Func", "__imp_?Bar@@3HA" };
			// Sorted by name, with the 1-based index of the member that defines each symbol: descriptors, CFunc, ?Foo, aux_Func, ?Bar
			const char* ecSymbols[] = { "#CFunc", "#aux_Func", "?Foo@@$$hYAXH@Z", "?Foo@@YAXH@Z", "CFunc", "__IMPORT_DESCRIPTOR_t", "__NULL_IMPORT_DESCRIPTOR", "__imp_?Bar@@3HA", "__imp_?Foo@@YAXH@Z", "__imp_CFunc", "__imp_aux_?Foo@@YAXH@Z", "__imp_aux_CFunc", "__imp_aux_Func", "__imp_aux_aux_Func", "aux_Func", "\x7ft_NULL_THUNK_DATA" };
			const u16 ecSymbolMembers[] = { 4, 6, 5, 5, 4, 1, 2, 7, 5, 4, 5, 4, 6, 6, 6, 3 };
			u8 linkerSymbolCount = arm64ec ? 3 : u8(sizeof(x64Symbols) / sizeof(x64Symbols[0]));
			Vector<u8> firstLinkerMember = { 0, 0, 0, linkerSymbolCount }; // Big endian symbol count
			firstLinkerMember.resize(4 + linkerSymbolCount * sizeof(u32)); // Offsets are not read
			appendNames(firstLinkerMember, x64Symbols, linkerSymbolCount);
			appendMember("/", firstLinkerMember);
			appendMember("/", Vector<u8>(8)); // Second linker member, not read

			if (arm64ec)
			{
				constexpr u32 EcSymbolCount = sizeof(ecSymbols) / sizeof(ecSymbols[0]);
				static_assert(sizeof(ecSymbolMembers) / sizeof(ecSymbolMembers[0]) == EcSymbolCount);
				Vector<u8> ecSymbolsMember(sizeof(u32) + EcSymbolCount * sizeof(u16));
				WriteTest(ecSymbolsMember, 0, EcSymbolCount);
				memcpy(ecSymbolsMember.data() + sizeof(u32), ecSymbolMembers, sizeof(ecSymbolMembers));
				appendNames(ecSymbolsMember, ecSymbols, EcSymbolCount);
				appendMember("/<ECSYMBOLS>/", ecSymbolsMember);
			}
			return data;
		}
	}

	UBA_TEST(ObjectFile, CoffExportDirectives)
	{
		(void)subCtx;

		Vector<u8> obj = MakeDirectiveObj("   /DEFAULTLIB:\"libcmt\" /EXPORT:\"?data@@3HA\",DATA /EXPORT:\"?func@@YAXXZ\" /EXPORT:bare,DATA /EXPORT:\"?lower@@3HA\",data /EXPORT:priv,PRIVATE /EXPORT:\"?ord@@3HA\",@5,NONAME,DATA /EXPORT:last,DATA");
		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_All, obj.data(), obj.size(), TC("directives.obj"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		const ExpectedExport expected[] =
		{
			{ "?data@@3HA", true },
			{ "?func@@YAXXZ", false },
			{ "bare", true },
			{ "?lower@@3HA", true },
			{ "priv", false },
			{ "?ord@@3HA", true },
			{ "last", true },
		};
		return CheckExports(logger, objectFile->GetExplicitExports(), expected, sizeof(expected) / sizeof(expected[0]));
	}

	UBA_TEST(ObjectFile, CoffExportsObjDataFlag)
	{
		(void)subCtx;

		// Simulate an older .exi file that lost DATA when parsing a quoted export.
		std::string dataSym = "?data@@3HA";
		std::string funcSym = "?func@@YAXXZ";
		StringKey dataKey = ToStringKeyRaw(dataSym.data(), dataSym.size());
		StringKey funcKey = ToStringKeyRaw(funcSym.data(), funcSym.size());

		AllExports allExports;
		allExports.try_emplace(dataKey, ExportInfo{ dataSym, 1, 0 });
		allExports.try_emplace(funcKey, ExportInfo{ funcSym, 0, 1 });
		AllExports explicitExports;
		explicitExports.try_emplace(dataKey, ExportInfo{ dataSym, 0, 0 });
		explicitExports.try_emplace(funcKey, ExportInfo{ funcSym, 0, 1 });
		AllExternalImports externalImports;
		AllInternalImports internalImports;
		ExtraExports extraExports;

		StringBuffer<> path;
		path.Append(testRootDir).Append(TCV("exports.obj"));
		CHECK_TRUE(ObjectFile::CreateExtraFile(logger, path, TCV("TestModule"), TCV("Win64"), ImageFileMachineAmd64, externalImports, internalImports, allExports, explicitExports, extraExports, true));

		ObjectFile* objectFile = ObjectFile::OpenAndParse(logger, ObjectFileParseMode_All, path.data);
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		const ExpectedExport expected[] =
		{
			{ "?data@@3HA", true },
			{ "?func@@YAXXZ", false },
		};
		return CheckExports(logger, objectFile->GetExplicitExports(), expected, sizeof(expected) / sizeof(expected[0]));
	}

	UBA_TEST(ObjectFile, CoffArm64ECExportDirectives)
	{
		(void)subCtx;

		Vector<u8> obj = MakeDirectiveObj("   /EXPORT:#CFunc,EXPORTAS,CFunc /EXPORT:\"?Foo@@$$hYAXH@Z,EXPORTAS,?Foo@@YAXH@Z\" /EXPORT:\"?Bar@@3HA\",DATA /EXPORT:#data,EXPORTAS,data");
		WriteTest(obj, 0, ImageFileMachineArm64EC);

		const ExpectedExport expected[] =
		{
			{ "CFunc", false, 1 },
			{ "?Foo@@YAXH@Z", false, 6 },
			{ "?Bar@@3HA", true },
			{ "data", false, 1 },
		};
		for (ObjectFileParseMode parseMode : { ObjectFileParseMode_Exports, ObjectFileParseMode_All })
		{
			ObjectFile* objectFile = ObjectFile::Parse(logger, parseMode, obj.data(), obj.size(), TC("arm64ec.obj"));
			CHECK_TRUE(objectFile != nullptr);
			auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });
			const UnorderedExports& exports = parseMode == ObjectFileParseMode_Exports ? objectFile->GetExports() : objectFile->GetExplicitExports();
			if (!CheckExports(logger, exports, expected, sizeof(expected) / sizeof(expected[0])))
				return false;
		}
		return true;
	}

	UBA_TEST(ObjectFile, CoffArm64ECSymbolsDemangled)
	{
		(void)subCtx;

		Vector<u8> obj = MakeArm64ECSymbolObj(ImageFileMachineArm64EC);
		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_All, obj.data(), obj.size(), TC("arm64ec.obj"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		const ExpectedExport expected[] =
		{
			{ "CFunc", false, 1 },
			{ "?Foo@@YAXH@Z", false, 6 },
			{ "?Bar@@3HA", true },
		};
		if (!CheckExports(logger, objectFile->GetExports(), expected, sizeof(expected) / sizeof(expected[0])))
			return false;

		const UnorderedSymbols& imports = objectFile->GetImports();
		CHECK_TRUE(imports.size() == 3);
		CHECK_TRUE(imports.find("Callee") != imports.end());
		CHECK_TRUE(imports.find("__imp_?Ext@@YAXXZ") != imports.end());
		CHECK_TRUE(imports.find("?Addr@@YAXXZ") != imports.end());
		return true;
	}

	UBA_TEST(ObjectFile, CoffX64SymbolsVerbatim)
	{
		(void)subCtx;

		Vector<u8> obj = MakeArm64ECSymbolObj(ImageFileMachineAmd64);
		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_All, obj.data(), obj.size(), TC("x64.obj"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		const ExpectedExport expected[] =
		{
			{ "#CFunc", false },
			{ "?Foo@@$$hYAXH@Z", false },
			{ "?Bar@@3HA", true },
			{ "#__local", false },
		};
		if (!CheckExports(logger, objectFile->GetExports(), expected, sizeof(expected) / sizeof(expected[0])))
			return false;

		const ExpectedExport expectedExplicit[] = { { "#CFunc", false } };
		if (!CheckExports(logger, objectFile->GetExplicitExports(), expectedExplicit, 1))
			return false;

		const UnorderedSymbols& imports = objectFile->GetImports();
		CHECK_TRUE(imports.size() == 4);
		CHECK_TRUE(imports.find("#Callee") != imports.end());
		CHECK_TRUE(imports.find("__imp_?Ext@@YAXXZ") != imports.end());
		CHECK_TRUE(imports.find("?Addr@@$$hYAXXZ") != imports.end());
		CHECK_TRUE(imports.find("?Addr@@YAXXZ") != imports.end());
		return true;
	}

	UBA_TEST(ObjectFile, SymbolFileArm64ECMangle)
	{
		(void)subCtx;

		Vector<u8> obj = MakeArm64ECSymbolObj(ImageFileMachineArm64EC);
		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_All, obj.data(), obj.size(), TC("arm64ec.obj"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		StringBuffer<> path;
		path.Append(testRootDir).Append(TCV("arm64ec.exi"));
		const tchar* exiFile = path.data;

		// v4 readers do not know the mangle, so a v4 file must not carry it
		for (bool verbose : { false, true })
		{
			const tchar* format = verbose ? TC("verbose") : TC("binary");
			for (u8 version : { u8(4), u8(5) })
			{
				CHECK_TRUE(objectFile->WriteImportsAndExports(logger, exiFile, verbose, version));
				SymbolFile symbolFile;
				CHECK_TRUE(symbolFile.ParseFile(logger, exiFile));

				u16 cMangle = version >= 5 ? 1 : 0;
				u16 cppMangle = version >= 5 ? 6 : 0;
				const ExpectedExport expected[] =
				{
					{ "CFunc", false, cMangle },
					{ "?Foo@@YAXH@Z", false, cppMangle },
					{ "?Bar@@3HA", true },
				};
				CHECK_TRUE(symbolFile.exports.size() == 3);
				for (const ExpectedExport& e : expected)
				{
					const ExportInfo* info = FindExport(symbolFile.exports, e.name);
					CHECK_TRUEF(info != nullptr, TC("%s v%u export %S missing"), format, u32(version), e.name);
					CHECK_TRUEF((info->isData != 0) == e.isData, TC("%s v%u export %S isData mismatch"), format, u32(version), e.name);
					CHECK_TRUEF(info->arm64ecMangle == e.arm64ecMangle, TC("%s v%u export %S arm64ecMangle %u, expected %u"), format, u32(version), e.name, u32(info->arm64ecMangle), u32(e.arm64ecMangle));
				}

				const ExpectedExport expectedExplicit[] = { { "CFunc", false, cMangle } };
				if (!CheckExports(logger, symbolFile.explicitExports, expectedExplicit, 1))
					return false;
			}
		}
		return true;
	}

	UBA_TEST(ObjectFile, CoffExportsObjMachine)
	{
		(void)subCtx;

		std::string symbol = "foo";
		AllExports allExports;
		allExports.try_emplace(ToStringKeyRaw(symbol.data(), symbol.size()), ExportInfo{ symbol, 0, 0 });
		AllInternalImports internalImports;
		internalImports.insert("__imp_foo");
		AllExternalImports externalImports;
		AllExports explicitExports;
		ExtraExports extraExports;

		StringBuffer<> path;
		path.Append(testRootDir).Append(TCV("exports.obj"));

		struct ExpectedMachine { u16 machine; u16 relocationType; };
		const ExpectedMachine expected[] =
		{
			{ ImageFileMachineAmd64, 0x0001 }, // IMAGE_REL_AMD64_ADDR64
			{ ImageFileMachineArm64, 0x000E }, // IMAGE_REL_ARM64_ADDR64
			{ ImageFileMachineArm64EC, 0x000E },
		};
		for (const ExpectedMachine& e : expected)
		{
			CHECK_TRUE(ObjectFile::CreateExtraFile(logger, path, TCV("TestModule"), TCV("Win64"), e.machine, externalImports, internalImports, allExports, explicitExports, extraExports, false));

			FileAccessor file(logger, path.data);
			CHECK_TRUE(file.OpenMemoryRead());
			const u8* data = file.GetData();
			TestCoffHeader header = ReadTest<TestCoffHeader>(data);
			CHECK_TRUEF(header.machine == e.machine, TC("Machine %x, expected %x"), u32(header.machine), u32(e.machine));
			TestCoffSection loopbacks = ReadTest<TestCoffSection>(data + sizeof(TestCoffHeader));
			CHECK_TRUE(loopbacks.relocationCount == 1);
			TestCoffRelocation relocation = ReadTest<TestCoffRelocation>(data + loopbacks.relocationsOffset);
			CHECK_TRUEF(relocation.type == e.relocationType, TC("Machine %x relocation type %x, expected %x"), u32(e.machine), u32(relocation.type), u32(e.relocationType));
		}
		return true;
	}

	UBA_TEST(ObjectFile, CoffExportsObjAuxImports)
	{
		(void)subCtx;

		AllExports allExports;
		for (const char* name : { "?Foo@@YAXH@Z", "CFunc", "aux_Name" })
			allExports.try_emplace(ToStringKeyRaw(name, strlen(name)), ExportInfo{ name, 0, 0 });
		AllExternalImports externalImports;
		externalImports.insert("__imp_aux_?Foo@@YAXH@Z");
		externalImports.insert("__imp_aux_Name");
		AllInternalImports internalImports;
		internalImports.insert("__imp_aux_CFunc");
		AllExports explicitExports;
		ExtraExports extraExports;

		StringBuffer<> path;
		path.Append(testRootDir).Append(TCV("exports.obj"));

		// Arm64EC code that takes the address of a dllimport function imports "__imp_aux_<name>". On other machines it is an import of "aux_<name>".
		const ExpectedExport arm64ecExports[] = { { "?Foo@@YAXH@Z", false }, { "aux_Name", false } };
		const ExpectedExport x64Exports[] = { { "aux_Name", false } };
		struct ExpectedMachine { u16 machine; const ExpectedExport* exports; u32 exportCount; const char* loopback; const char* loopbackTarget; };
		const ExpectedMachine expected[] =
		{
			{ ImageFileMachineArm64EC, arm64ecExports, 2, "__imp_aux_CFunc", "CFunc" },
			{ ImageFileMachineAmd64, x64Exports, 1, nullptr, nullptr },
		};
		for (const ExpectedMachine& e : expected)
		{
			CHECK_TRUE(ObjectFile::CreateExtraFile(logger, path, TCV("TestModule"), TCV("Win64"), e.machine, externalImports, internalImports, allExports, explicitExports, extraExports, true));

			{
				ObjectFile* objectFile = ObjectFile::OpenAndParse(logger, ObjectFileParseMode_All, path.data);
				CHECK_TRUE(objectFile != nullptr);
				auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });
				if (!CheckExports(logger, objectFile->GetExplicitExports(), e.exports, e.exportCount))
					return false;
			}

			// The parser skips "__" symbols, so read the loopback symbols directly: the undefined target, then the defined slot
			FileAccessor file(logger, path.data);
			CHECK_TRUE(file.OpenMemoryRead());
			const u8* data = file.GetData();
			TestCoffHeader header = ReadTest<TestCoffHeader>(data);
			u32 expectedSymbolCount = e.loopback ? 2 : 0;
			CHECK_TRUEF(header.symbolCount == expectedSymbolCount, TC("Machine %x symbol count %u, expected %u"), u32(e.machine), header.symbolCount, expectedSymbolCount);
			if (!e.loopback)
				continue;
			const char* strings = (const char*)data + header.symbolTableOffset + header.symbolCount * sizeof(TestCoffSymbol);
			TestCoffSymbol target = ReadTest<TestCoffSymbol>(data + header.symbolTableOffset);
			TestCoffSymbol slot = ReadTest<TestCoffSymbol>(data + header.symbolTableOffset + sizeof(TestCoffSymbol));
			CHECK_TRUEF(target.section == 0 && strcmp(strings + target.nameOffset, e.loopbackTarget) == 0, TC("Loopback target %S, expected %S"), strings + target.nameOffset, e.loopbackTarget);
			CHECK_TRUEF(slot.section == 1 && strcmp(strings + slot.nameOffset, e.loopback) == 0, TC("Loopback slot %S, expected %S"), strings + slot.nameOffset, e.loopback);
		}
		return true;
	}

	UBA_TEST_IF(ObjectFile, ImportLibX64Symbols, IsWindows)
	{
		(void)subCtx;

		Vector<u8> lib = MakeImportLib(false);
		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_Exports, lib.data(), lib.size(), TC("t.lib"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		CHECK_TRUE(strcmp(objectFile->GetLibName(), "t") == 0);
		const ExpectedExport expected[] =
		{
			{ "CFunc", false },
			{ "?Foo@@YAXH@Z", false },
			{ "aux_Func", false },
			{ "?Bar@@3HA", true },
		};
		return CheckExports(logger, objectFile->GetExports(), expected, sizeof(expected) / sizeof(expected[0]));
	}

	UBA_TEST_IF(ObjectFile, ImportLibArm64ECSymbols, IsWindows)
	{
		(void)subCtx;

		Vector<u8> lib = MakeImportLib(true);
		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_Exports, lib.data(), lib.size(), TC("t.lib"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		CHECK_TRUE(strcmp(objectFile->GetLibName(), "t") == 0);
		const ExpectedExport expected[] =
		{
			{ "CFunc", false, 1 },
			{ "?Foo@@YAXH@Z", false, 6 },
			{ "aux_Func", false, 1 },
			{ "?Bar@@3HA", true },
		};
		if (!CheckExports(logger, objectFile->GetExports(), expected, sizeof(expected) / sizeof(expected[0])))
			return false;

		// The import lib writer orders exports by index, so the index must keep the member order
		const char* memberOrder[] = { "CFunc", "?Foo@@YAXH@Z", "aux_Func", "?Bar@@3HA" };
		for (u32 i = 1; i != sizeof(memberOrder) / sizeof(memberOrder[0]); ++i)
		{
			u32 previousIndex = FindExport(objectFile->GetExports(), memberOrder[i - 1])->index;
			u32 index = FindExport(objectFile->GetExports(), memberOrder[i])->index;
			CHECK_TRUEF(previousIndex < index, TC("Export %S index %u is not after %S index %u"), memberOrder[i], index, memberOrder[i - 1], previousIndex);
		}
		return true;
	}

	UBA_TEST(ObjectFile, ElfDataExportAlignment)
	{
		(void)subCtx;

		// A relocatable object with an over-aligned global at the start of its section, a global partway into a
		// section, a common symbol, a global whose section index is in the extended index table, and a function.
		struct TestElfSym { u32 name; u8 info; u8 other; u16 section; u64 value; u64 size; };
		static_assert(sizeof(TestElfSym) == 24);
		constexpr u8 Global = 1 << 4;
		constexpr u8 Object = 1;
		constexpr u8 Func = 2;
		constexpr u32 NoBits = 8; // SHT_NOBITS

		const char sectionNames[] = "\0.shstrtab\0.strtab\0.symtab\0.symtab_shndx\0.bss.Big\0.data.Mixed";
		const char symbolNames[] = "\0Big\0Mixed\0Common\0Extended\0Function";
		const TestElfSym symbols[] =
		{
			{},
			{ 1, Global | Object, 0, 6, 0, 256 },
			{ 5, Global | Object, 0, 7, 16, 8 },
			{ 11, Global | Object, 0, 0xfff2, 32, 8 },
			{ 18, Global | Object, 0, 0xffff, 0, 512 },
			{ 27, Global | Func, 0, 7, 0, 4 },
		};
		const u32 extendedIndices[] = { 0, 0, 0, 0, 6, 0 };

		constexpr u32 SectionCount = 8;
		u64 sectionNamesOffset = sizeof(Elf64FileHeader) + SectionCount * sizeof(Elf64SectionHeader);
		u64 symbolNamesOffset = sectionNamesOffset + sizeof(sectionNames);
		u64 symbolsOffset = (symbolNamesOffset + sizeof(symbolNames) + 7) & ~7ull;
		u64 extendedIndicesOffset = symbolsOffset + sizeof(symbols);
		Vector<u8> obj;
		obj.resize(extendedIndicesOffset + sizeof(extendedIndices));

		Elf64FileHeader header = {};
		memcpy(header.e_ident, ELFMAG, SELFMAG);
		header.e_ident[EI_CLASS] = ELFCLASS64;
		header.e_ident[5] = 1; // Little endian
		header.e_ident[6] = 1; // Version
		header.e_type = 1; // Relocatable
		header.e_machine = 62; // x86-64
		header.e_version = 1;
		header.e_shoff = sizeof(Elf64FileHeader);
		header.e_ehsize = sizeof(Elf64FileHeader);
		header.e_shentsize = sizeof(Elf64SectionHeader);
		header.e_shnum = SectionCount;
		header.e_shstrndx = 1;
		WriteTest(obj, 0, header);

		auto writeSection = [&](u32 index, u32 name, u32 type, u64 offset, u64 size, u32 link, u64 alignment, u64 entrySize)
			{
				Elf64SectionHeader section = {};
				section.sh_name = name;
				section.sh_type = type;
				section.sh_offset = offset;
				section.sh_size = size;
				section.sh_link = link;
				section.sh_addralign = alignment;
				section.sh_entsize = entrySize;
				WriteTest(obj, sizeof(Elf64FileHeader) + index * sizeof(Elf64SectionHeader), section);
			};
		writeSection(1, 1, SHT_STRTAB, sectionNamesOffset, sizeof(sectionNames), 0, 1, 0);
		writeSection(2, 11, SHT_STRTAB, symbolNamesOffset, sizeof(symbolNames), 0, 1, 0);
		writeSection(3, 19, SHT_SYMTAB, symbolsOffset, sizeof(symbols), 2, 8, sizeof(TestElfSym));
		writeSection(4, 27, SHT_SYMTAB_SHNDX, extendedIndicesOffset, sizeof(extendedIndices), 3, 4, sizeof(u32));
		writeSection(5, 0, NoBits, 0, 0, 0, 1, 0);
		writeSection(6, 41, NoBits, 0, 768, 0, 128, 0);
		writeSection(7, 50, SHT_PROGBITS, 0, 0, 0, 64, 0);
		memcpy(obj.data() + sectionNamesOffset, sectionNames, sizeof(sectionNames));
		memcpy(obj.data() + symbolNamesOffset, symbolNames, sizeof(symbolNames));
		memcpy(obj.data() + symbolsOffset, symbols, sizeof(symbols));
		memcpy(obj.data() + extendedIndicesOffset, extendedIndices, sizeof(extendedIndices));

		ObjectFile* objectFile = ObjectFile::Parse(logger, ObjectFileParseMode_All, obj.data(), obj.size(), TC("aligned.o"));
		CHECK_TRUE(objectFile != nullptr);
		auto deleteObjectFile = MakeGuard([&]() { delete objectFile; });

		struct ExpectedAlignment { const char* name; bool isData; u32 alignment; };
		const ExpectedAlignment expected[] =
		{
			{ "Big", true, 128 },
			{ "Mixed", true, 16 },
			{ "Common", true, 32 },
			{ "Extended", true, 128 },
			{ "Function", false, 0 },
		};
		for (const ExpectedAlignment& e : expected)
		{
			const ExportInfo* info = FindExport(objectFile->GetExports(), e.name);
			CHECK_TRUEF(info != nullptr, TC("Export %S missing"), e.name);
			CHECK_TRUEF((info->isData != 0) == e.isData, TC("Export %S isData mismatch: %u"), e.name, u32(info->isData));
			CHECK_TRUEF(info->alignment == e.alignment, TC("Export %S alignment %u, expected %u"), e.name, info->alignment, e.alignment);
		}
		return true;
	}
}
