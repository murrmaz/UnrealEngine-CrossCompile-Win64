// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "UbaApplicationRules.h"
#include "UbaConfig.h"
#include "UbaFileAccessor.h"
#include "UbaNetworkBackendMemory.h"
#include "UbaNetworkClient.h"
#include "UbaNetworkMessage.h"
#include "UbaNetworkServer.h"
#include "UbaProcess.h"
#include "UbaSessionClient.h"
#include "UbaSessionServer.h"
#include "UbaSessionCreateInfo.h"
#include "UbaStorage.h"
#include "UbaTest.h"

UBA_DEFINE_TEST_GROUP(LibraryLookup, 156)

namespace uba
{
	enum class LibraryFailure { Request, Retrieve, Copy };

	static bool TestLibraryLookupRetry(LoggerWithWriter& logger, const StringBufferBase& testRootDir, LibraryFailure failure)
	{
		bool hasLibrary = failure != LibraryFailure::Request;
		NetworkBackendMemory backend(logger.m_writer);
		bool ctorSuccess = true;
		NetworkServer server(ctorSuccess, logger.m_writer);
		NetworkClient client(ctorSuccess, logger.m_writer);
		CHECK_TRUE(ctorSuccess);
		Atomic<u32> requests = 0;
		CasKey casKey = CasKeyZero;
		StringBuffer<> sourceName;
		server.RegisterService(SessionServiceId, [&](const ConnectionInfo&, const WorkContext&, MessageInfo& messageInfo, BinaryReader&, BinaryWriter& writer)
			{
				CHECK_TRUE(messageInfo.type == SessionMessageType_EnsureBinaryFile);
				++requests;
				writer.WriteCasKey(casKey);
				writer.WriteString(sourceName);
				return true;
			});
		auto disconnect = MakeGuard([&]() { client.Disconnect(); server.DisconnectClients(); backend.StopListen(); });
		CHECK_TRUE(server.StartListen(backend, 1234));

		StringBuffer<> root;
		root.Append(testRootDir).Append(TCV("LibraryLookup"));
		CHECK_TRUE(DeleteAllFiles(logger, root.data));
		struct TestStorage : StorageImpl
		{
			using StorageImpl::StorageImpl;
			bool failRetrieve = false;
			bool failCopy = false;
			u32 retrieves = 0;
			u32 copies = 0;
			virtual bool RetrieveCasFile(RetrieveResult& out, const CasKey& key, StringKey, const tchar*, FileMappingBuffer*, bool, u64, bool, u32) override
			{
				out.casKey = key;
				if (++retrieves <= 2 && failRetrieve)
					return false;
				StringBuffer<> name;
				if (!GetCasFileName(name, key))
					return false;
				FileAccessor file(m_logger, name.data);
				if (!file.OpenMemoryRead())
					return false;
				out.size = file.GetSize();
				return true;
			}
			virtual bool CopyOrLink(const CasKey& key, const tchar* destination, u32 attributes, bool compressed, u32 clientId, const FormattingFunc& formatting, bool isTemp, bool allowHardLink) override
			{
				if (++copies <= 2 && failCopy)
					return false;
				return StorageImpl::CopyOrLink(key, destination, attributes, compressed, clientId, formatting, isTemp, allowHardLink);
			}
		};
		StorageCreateInfo storageInfo(root.data, logger.m_writer, client);
		storageInfo.storeCompressed = false;
		TestStorage storage(storageInfo);
		storage.failRetrieve = failure == LibraryFailure::Retrieve;
		storage.failCopy = failure == LibraryFailure::Copy;
		CHECK_TRUE(storage.LoadCasTable(false));
		const u8 contents[] = { 'l', 'i', 'b' };
		if (hasLibrary)
		{
			sourceName.Append(root).EnsureEndsWithSlash().Append(TCV("source-library.so"));
			FileAccessor source(logger, sourceName.data);
			CHECK_TRUE(source.CreateWrite());
			CHECK_TRUE(source.Write(contents, sizeof(contents)));
			CHECK_TRUE(source.Close());
			CHECK_TRUE(storage.StoreCasFile(casKey, sourceName.data, CasKeyZero, false));
			CHECK_TRUE(casKey != CasKeyZero);
		}
		SessionClientCreateInfo sessionInfo(storage, client, logger.m_writer);
		sessionInfo.rootDir = root.data;
		SessionClient sessionClient(sessionInfo);
		ProcessStartInfo startInfo;
		startInfo.application = GetSystemApplication();
		startInfo.workingDir = root.data;

		for (u32 attempt = 0; attempt != (hasLibrary ? 5u : 4u); ++attempt)
		{
			if (attempt == (hasLibrary ? 0u : 2u))
				CHECK_TRUE(client.Connect(backend, TC("127.0.0.1"), 1234));
			if (attempt == 4)
				startInfo.workingDir = testRootDir.data; // New name lookup, same staged binary.
			ProcessImpl process(sessionClient, attempt + 1, nullptr, true);
			process.m_startInfo = ProcessStartInfoHolder(startInfo);
			StackBinaryWriter<128> request;
			request.WriteString(TCV("missing-library.so"));
			request.WriteStringKey(StringKeyZero);
			request.WriteU16(0);
			BinaryReader reader(request.GetData(), 0, request.GetPosition());
			StackBinaryWriter<4096> response;
			CHECK_TRUE(process.HandleGetFullFileName(reader, response));
			if (storage.failRetrieve && attempt < 2)
				CHECK_TRUE(storage.copies == 0);
			CHECK_TRUE(process.HasFailedMessage() == (attempt < 2));
			u32 expectedRequests = hasLibrary ? Min(attempt + 1, 3u) : u32(attempt >= 2);
			if (attempt == 4)
				++expectedRequests;
			CHECK_TRUE(requests == expectedRequests);
			BinaryReader result(response.GetData(), 0, response.GetPosition());
			TString fileName = result.ReadString();
			if (hasLibrary)
			{
				CHECK_TRUE(storage.retrieves == expectedRequests);
				CHECK_TRUE(storage.copies == (storage.failCopy ? Min(attempt + 1, 3u) : u32(attempt >= 2)));
				if (storage.failRetrieve && attempt < 2)
					CHECK_TRUE(fileName.empty());
				else
					CHECK_TRUE(FileExists(logger, fileName.c_str()) == (attempt >= 2));
				if (attempt >= 2)
				{
					FileAccessor file(logger, fileName.c_str());
					CHECK_TRUE(file.OpenMemoryRead());
					CHECK_TRUE(file.GetSize() == sizeof(contents));
					CHECK_TRUE(!memcmp(file.GetData(), contents, sizeof(contents)));
				}
			}
			else
				CHECK_TRUE(fileName == (attempt >= 2 ? TC("missing-library.so") : TC("")));
			CHECK_TRUE(result.ReadString() == sourceName.data);
			result.ReadU32();
			CHECK_TRUE(!result.GetLeft());
		}

		ProcessImpl process(sessionClient, 6, nullptr, true);
		process.m_startInfo = ProcessStartInfoHolder(startInfo);
		StringBuffer<> writtenName(root);
		writtenName.EnsureEndsWithSlash().Append(TCV("written-library.so"));
		StringBuffer<> backedName(root);
		backedName.EnsureEndsWithSlash().Append(TCV("backing-file"));
		StringKey key = CaseInsensitiveFs ? ToStringKeyLower(writtenName) : ToStringKey(writtenName);
		process.m_shared.writtenFiles[key].backedName = backedName.data;
		for (u32 attempt = 0; attempt != 2; ++attempt)
		{
			StackBinaryWriter<2048> request;
			request.WriteString(writtenName);
			request.WriteStringKey(key);
			request.WriteU16(0);
			BinaryReader reader(request.GetData(), 0, request.GetPosition());
			StackBinaryWriter<4096> response;
			CHECK_TRUE(process.HandleGetFullFileName(reader, response));
			CHECK_TRUE(!process.HasFailedMessage() && requests == (hasLibrary ? 4u : 1u));
			BinaryReader result(response.GetData(), 0, response.GetPosition());
			CHECK_TRUE(result.ReadString() == backedName.data);
			CHECK_TRUE(result.ReadString() == writtenName.data);
			result.ReadU32();
			CHECK_TRUE(!result.GetLeft());
			process.m_shared.writtenFiles.clear();
		}
		return true;
	}

	UBA_TEST(LibraryLookup, RetryFailedRequest)
	{
		return TestLibraryLookupRetry(logger, testRootDir, LibraryFailure::Request);
	}

	UBA_TEST(LibraryLookup, RetryFailedCopy)
	{
		return TestLibraryLookupRetry(logger, testRootDir, LibraryFailure::Copy);
	}

	UBA_TEST(LibraryLookup, RetryFailedRetrieve)
	{
		return TestLibraryLookupRetry(logger, testRootDir, LibraryFailure::Retrieve);
	}

	static bool CheckFailedLibraryReuse(LoggerWithWriter& logger, ProcessImpl& process)
	{
		process.m_runningRemote = true;
		process.m_trackedInputs.push_back(1);
		auto childCount = process.m_childProcesses.size();
		StackBinaryWriter<1024> request;
		request.WriteU32(0);
		request.WriteU32(0);
		ProcessStats().Write(request);
		KernelStats().Write(request);
		BinaryReader reader(request.GetData(), 0, request.GetPosition());
		StackBinaryWriter<16> response;
		CHECK_TRUE(process.HandleGetNextProcess(reader, response));
		BinaryReader result(response.GetData(), 0, response.GetPosition());
		CHECK_TRUE(!result.ReadBool());
		CHECK_TRUE(result.ReadBool());
		CHECK_TRUE(!result.GetLeft());
		CHECK_TRUE(process.HasFailedMessage());
		CHECK_TRUE(process.m_trackedInputs.size() == 1);
		CHECK_TRUE(process.m_childProcesses.size() == childCount);
		return true;
	}

	static bool CheckLibraryRequestCapacity(LoggerWithWriter& logger, const StringBufferBase& testRootDir, u32 extraBytes, bool oversizedFields, bool unicode)
	{
		NetworkBackendMemory backend(logger.m_writer);
		bool ctorSuccess = true;
		NetworkServer server(ctorSuccess, logger.m_writer);
		NetworkClientCreateInfo clientInfo(logger.m_writer);
		clientInfo.sendSize = 4096;
		NetworkClient client(ctorSuccess, clientInfo);
		CHECK_TRUE(ctorSuccess);
		StackBinaryWriter<8192> expected;
		TString virtualPath = IsWindows ? TC("C:\\") : TC("/");
		virtualPath.append(TString(1100, 'a'));
		Atomic<u32> requests = 0;
		server.RegisterService(SessionServiceId, [&](const ConnectionInfo&, const WorkContext&, MessageInfo& messageInfo, BinaryReader& reader, BinaryWriter& writer)
			{
				++requests;
				CHECK_TRUE(messageInfo.type == SessionMessageType_EnsureBinaryFile);
				CHECK_TRUE(reader.GetLeft() == expected.GetPosition() - client.GetMessageHeaderSize());
				CHECK_TRUE(!memcmp(reader.GetPositionData(), expected.GetData() + client.GetMessageHeaderSize(), reader.GetLeft()));
				writer.WriteCasKey(CasKeyZero);
				writer.WriteString(virtualPath);
				return true;
			});
		auto disconnect = MakeGuard([&]() { client.Disconnect(); server.DisconnectClients(); backend.StopListen(); });
		CHECK_TRUE(server.StartListen(backend, 1234));
		CHECK_TRUE(client.Connect(backend, TC("127.0.0.1"), 1234));
		StringBuffer<> root(testRootDir);
		root.Append(TCV("LibraryRequest"));
		CHECK_TRUE(DeleteAllFiles(logger, root.data));
		StorageCreateInfo storageInfo(root.data, logger.m_writer, client);
		StorageImpl storage(storageInfo);
		SessionClientCreateInfo sessionInfo(storage, client, logger.m_writer);
		sessionInfo.rootDir = root.data;
		SessionClient session(sessionInfo);
		TString workingDir = IsWindows ? TC("C:\\LibraryRequest\\") : TC("/LibraryRequest/");
		if (oversizedFields)
			workingDir.append(TString(clientInfo.sendSize, 'a'));
		if (unicode)
			for (u32 i = 0; i != 100; ++i)
				workingDir.append(TC("\u20ac"));
		ProcessStartInfoHolder startInfo;
		startInfo.applicationStr = GetSystemApplication();
		startInfo.application = startInfo.applicationStr.c_str();
		startInfo.workingDirStr = workingDir;
		startInfo.workingDir = startInfo.workingDirStr.c_str();
		StringBuffer<> applicationDir;
		applicationDir.AppendDir(startInfo.application);
		for (u32 attempt = 0; attempt != (extraBytes ? 2u : 1u); ++attempt)
		{
			expected.Reset();
			NetworkMessage message(client, SessionServiceId, SessionMessageType_EnsureBinaryFile, expected);
			expected.WriteBool(IsLinux);
			expected.WriteBool(IsRunningArm());
			expected.WriteByte(u8(HostOperatingSystem));
			expected.WriteString(TCV("missing-library.so"));
			expected.WriteStringKey(StringKeyZero);
			expected.WriteString(applicationDir);
			expected.WriteString(workingDir);
			StackBinaryWriter<8192> paths;
			if (!oversizedFields)
			{
				CHECK_TRUE(expected.GetPosition() + 2 <= clientInfo.sendSize);
				u32 remaining = u32(clientInfo.sendSize - expected.GetPosition()) + (attempt == 0 ? extraBytes : 0);
				TString path(63, 'a');
				while (remaining)
				{
					u32 bytes = Min(remaining, 64u);
					if (remaining - bytes == 1)
						--bytes;
					CHECK_TRUE(bytes >= 2);
					paths.WriteString(path.data(), bytes - 1);
					remaining -= bytes;
				}
			}
			expected.WriteBytes(paths.GetData(), paths.GetPosition());
			bool fits = expected.GetPosition() <= clientInfo.sendSize;
			ProcessImpl process(session, attempt + 1, nullptr, true);
			process.m_startInfo = startInfo;
			StackBinaryWriter<8192> request;
			request.WriteString(TCV("missing-library.so"));
			request.WriteStringKey(StringKeyZero);
			request.WriteU16(u16(paths.GetPosition()));
			request.WriteBytes(paths.GetData(), paths.GetPosition());
			BinaryReader reader(request.GetData(), 0, request.GetPosition());
			StackBinaryWriter<4096> response;
			CHECK_TRUE(process.HandleGetFullFileName(reader, response));
			CHECK_TRUE(process.HasFailedMessage() == !fits);
			CHECK_TRUE(requests == u32(fits));
			BinaryReader result(response.GetData(), 0, response.GetPosition());
			CHECK_TRUE(result.ReadString() == (fits ? TC("missing-library.so") : TC("")));
			CHECK_TRUE(result.ReadString() == (fits ? virtualPath.c_str() : TC("")));
			result.ReadU32();
			CHECK_TRUE(!result.GetLeft());
			if (!fits)
			{
				CHECK_TRUE(CheckFailedLibraryReuse(logger, process));
				ProcessImpl parent(session, 10, nullptr, true);
				auto& child = *new ProcessImpl(session, 11, &parent, true);
				ProcessHandle childHandle(&child);
				child.CallSession(process.m_firstMessageError, false);
				CHECK_TRUE(child.m_waitForParent.Create());
				child.m_messageThreadDone.Set();
				parent.m_childProcesses.push_back(childHandle);
				parent.WaitForChildrenExit();
				CHECK_TRUE(parent.m_firstMessageError == process.m_firstMessageError);
				CHECK_TRUE(CheckFailedLibraryReuse(logger, parent));
				CHECK_TRUE(requests == 0);
			}
		}
		return true;
	}

	UBA_TEST(LibraryLookup, RequestExactFit)
	{
		return CheckLibraryRequestCapacity(logger, testRootDir, 0, false, false);
	}

	UBA_TEST(LibraryLookup, RequestExactFitUnicode)
	{
		return CheckLibraryRequestCapacity(logger, testRootDir, 0, false, true);
	}

	UBA_TEST(LibraryLookup, RequestTooLarge)
	{
		return CheckLibraryRequestCapacity(logger, testRootDir, 1, false, false);
	}

	UBA_TEST(LibraryLookup, RequestTooLargeUnicode)
	{
		return CheckLibraryRequestCapacity(logger, testRootDir, 1, false, true);
	}

	UBA_TEST(LibraryLookup, RequestFieldsTooLarge)
	{
		return CheckLibraryRequestCapacity(logger, testRootDir, 0, true, false);
	}

	static bool CheckLibraryFailureOutputs(LoggerWithWriter& logger, const StringBufferBase& testRootDir, bool early, bool childFailure, bool ownFailure, bool writeOnFail)
	{
		struct OutputRules : ApplicationRules
		{
			bool early = false;
			virtual bool ShouldWriteFilesBeforeWaitOnExit() const override { return early; }
		};
		struct OutputSession : Session
		{
			OutputSession(const SessionCreateInfo& info, WorkManager& work) : Session(info, TC(""), false, work) {}
			using Session::Create;
			using Session::m_detoursLibrary;
			OutputRules rules;
			bool childFailure = false;
			bool ownFailure = false;
			u32 writes = 0;
			bool wroteBeforeWait = false;
			virtual bool ProcessThreadStart(ProcessImpl& process) override
			{
				rules.index = process.m_startInfo.rules->index;
				process.m_startInfo.rules = &rules;
				if (ownFailure)
					process.CallSession(MessageType_GetFullFileName, false);
				else
				{
					auto& child = *new ProcessImpl(*this, 100, &process, true);
					ProcessHandle handle(&child);
					if (!child.m_waitForParent.Create())
						return false;
					child.CallSession(MessageType_GetFullFileName, !childFailure);
					child.m_messageThreadDone.Set();
					process.m_childProcesses.push_back(handle);
				}
				return true;
			}
			virtual bool WriteFilesToDisk(ProcessImpl& process, WrittenFile**, u32) override
			{
				++writes;
				wroteBeforeWait = process.m_nativeProcessHandle != InvalidProcHandle;
				return true;
			}
		};
		StringBuffer<> root(testRootDir);
		root.Append(TCV("LibraryFailureOutputs"));
		CHECK_TRUE(DeleteAllFiles(logger, root.data));
		bool ctorSuccess = true;
		NetworkServer server(ctorSuccess, logger.m_writer);
		CHECK_TRUE(ctorSuccess);
		StorageCreateInfo storageInfo(root.data, logger.m_writer, server);
		StorageImpl storage(storageInfo);
		SessionCreateInfo sessionInfo(storage, logger.m_writer);
		sessionInfo.rootDir = root.data;
		OutputSession session(sessionInfo, server);
		StringBuffer<> detoursLib;
		CHECK_TRUE(GetDirectoryOfCurrentModule(logger, detoursLib));
		detoursLib.EnsureEndsWithSlash().Append(UBA_DETOURS_LIBRARY);
		char detoursPath[MaxPath];
		detoursLib.Parse(detoursPath, sizeof_array(detoursPath));
		session.m_detoursLibrary[u32(HostOperatingSystem)][IsHostArm] = detoursPath;
		CHECK_TRUE(session.Create(sessionInfo));
		session.rules.early = early;
		session.childFailure = childFailure;
		session.ownFailure = ownFailure;
		StringBuffer<> testApp;
		GetTestAppPath(logger, testApp);
		ProcessStartInfo startInfo;
		startInfo.application = testApp.data;
		startInfo.arguments = TC("write=library-output,contents");
		startInfo.workingDir = root.data;
		startInfo.writeOutputFilesOnFail = writeOnFail;
		ProcessHandle handle = session.RunProcess(startInfo, false);
		CHECK_TRUE(handle.IsValid());
		u32 expectedExitCode = childFailure || ownFailure ? UBA_EXIT_CODE(1) : 0;
		if (handle.GetExitCode() != expectedExitCode)
			for (auto& line : handle.GetLogLines())
				logger.Info(TC("%s"), line.text.c_str());
		CHECK_TRUEF(handle.GetExitCode() == expectedExitCode, TC("Unexpected exit code %u"), handle.GetExitCode());
		bool shouldWrite = writeOnFail || !(childFailure || ownFailure);
		CHECK_TRUE(session.writes == u32(shouldWrite));
		CHECK_TRUE(session.wroteBeforeWait == (early && shouldWrite));
		return true;
	}

	UBA_TEST(LibraryLookup, OutputEarlyControl)
	{
		return CheckLibraryFailureOutputs(logger, testRootDir, true, false, false, false);
	}

	UBA_TEST(LibraryLookup, OutputFailedChild)
	{
		return CheckLibraryFailureOutputs(logger, testRootDir, false, true, false, false);
	}

	UBA_TEST(LibraryLookup, OutputFailedChildEarly)
	{
		return CheckLibraryFailureOutputs(logger, testRootDir, true, true, false, false);
	}

	UBA_TEST(LibraryLookup, OutputFailedParentEarly)
	{
		return CheckLibraryFailureOutputs(logger, testRootDir, true, false, true, false);
	}

	UBA_TEST(LibraryLookup, OutputFailureOptIn)
	{
		return CheckLibraryFailureOutputs(logger, testRootDir, true, true, false, true);
	}

	UBA_TEST(LibraryLookup, RetryFailedDirectory)
	{
		StringBuffer<> root(testRootDir);
		root.Append(TCV("LibraryLookupDirectory"));
		CHECK_TRUE(DeleteAllFiles(logger, root.data));
		CHECK_TRUE(CreateDirectoryW(root.data));
		auto cleanup = MakeGuard([&]() { DeleteAllFiles(logger, root.data); });
		for (bool nested : {false, true})
		{
			StringBuffer<> blocker(root);
			blocker.EnsureEndsWithSlash().Append(TCV("blocker"));
			CHECK_TRUE(CreateTestFile(logger, root, TCV("blocker"), TCV("")));
			StringBuffer<> directory(blocker);
			directory.EnsureEndsWithSlash();
			if (nested)
				directory.Append(TCV("parent")).Append(PathSeparator);
			directory.Append(TCV("leaf"));
			DirectoryCache cache;
			CHECK_TRUE(!cache.CreateDirectory(logger, directory.data));
			CHECK_TRUE(!cache.CreateDirectory(logger, directory.data));
			CHECK_TRUE(DeleteFileW(blocker.data));
			CHECK_TRUE(CreateDirectoryW(blocker.data));
			bool alreadyExists = true;
			CHECK_TRUE(cache.CreateDirectory(logger, directory.data, &alreadyExists));
			u32 attributes = GetFileAttributesW(directory.data);
			CHECK_TRUE(!alreadyExists && attributes != INVALID_FILE_ATTRIBUTES && IsDirectory(attributes));
			CHECK_TRUE(cache.CreateDirectory(logger, directory.data, &alreadyExists));
			CHECK_TRUE(alreadyExists);
			CHECK_TRUE(DeleteAllFiles(logger, blocker.data));
		}
		return true;
	}

	enum class BinaryStagingCase { FileNameCase, SameContent, AliasedDirectory, ContentConflict, CacheApplicationBoundary, CacheWorkingDirectoryBoundary };

	static bool CheckBinaryStagingCase(LoggerWithWriter& logger, const StringBufferBase& testRootDir, BinaryStagingCase testCase)
	{
		bool conflict = testCase == BinaryStagingCase::ContentConflict;
		bool sameContent = testCase == BinaryStagingCase::SameContent;
		bool aliasDirectory = testCase == BinaryStagingCase::AliasedDirectory;
		bool cacheBoundary = testCase == BinaryStagingCase::CacheApplicationBoundary || testCase == BinaryStagingCase::CacheWorkingDirectoryBoundary;
		NetworkBackendMemory backend(logger.m_writer);
		bool ctorSuccess = true;
		NetworkServer server(ctorSuccess, logger.m_writer);
		NetworkClient client(ctorSuccess, logger.m_writer);
		CHECK_TRUE(ctorSuccess);
		StringBuffer<> root(testRootDir);
		root.Append(TCV("BinaryStagingCase"));
		CHECK_TRUE(DeleteAllFiles(logger, root.data));
		struct TestStorage : StorageImpl
		{
			using StorageImpl::StorageImpl;
			u32 copies = 0;
			virtual bool RetrieveCasFile(RetrieveResult& out, const CasKey& key, StringKey, const tchar*, FileMappingBuffer*, bool, u64, bool, u32) override
			{
				out.casKey = key;
				StringBuffer<> name;
				if (!GetCasFileName(name, key))
					return false;
				FileAccessor file(m_logger, name.data);
				if (!file.OpenMemoryRead())
					return false;
				out.size = file.GetSize();
				return true;
			}
			virtual bool CopyOrLink(const CasKey& key, const tchar* destination, u32 attributes, bool compressed, u32 clientId, const FormattingFunc& formatting, bool isTemp, bool allowHardLink) override
			{
				++copies;
				return StorageImpl::CopyOrLink(key, destination, attributes, compressed, clientId, formatting, isTemp, allowHardLink);
			}
		};
		StorageCreateInfo storageInfo(root.data, logger.m_writer, client);
		storageInfo.storeCompressed = false;
		TestStorage storage(storageInfo);
		CHECK_TRUE(storage.LoadCasTable(false));
		StringBuffer<> sources[2];
		CasKey keys[2];
		StringView contents[2] = {TCV("first"), !sameContent && (conflict || cacheBoundary || !CaseInsensitiveFs) ? TCV("second") : TCV("first")};
		CHECK_TRUE(CreateTestFile(sources[0], logger, root, TCV("source0"), contents[0]));
		StringBuffer<> caseProbe(root);
		caseProbe.EnsureEndsWithSlash().Append(TCV("SOURCE0"));
		bool stagingConflict = conflict || aliasDirectory || (!cacheBoundary && !CaseInsensitiveFs && !sameContent && FileExists(logger, caseProbe.data));
		CHECK_TRUE(CreateTestFile(sources[1], logger, root, TCV("source1"), contents[1]));
		for (u32 i = 0; i != 2; ++i)
			CHECK_TRUE(storage.StoreCasFile(keys[i], sources[i].data, CasKeyZero, false));
		Atomic<u32> requests = 0;
		server.RegisterService(SessionServiceId, [&](const ConnectionInfo&, const WorkContext&, MessageInfo& info, BinaryReader&, BinaryWriter& writer)
			{
				CHECK_TRUE(info.type == SessionMessageType_EnsureBinaryFile);
				u32 index = requests++ % 2;
				writer.WriteCasKey(keys[index]);
				writer.WriteString(sources[index]);
				return true;
			});
		auto disconnect = MakeGuard([&]() { client.Disconnect(); server.DisconnectClients(); backend.StopListen(); });
		CHECK_TRUE(server.StartListen(backend, 1234));
		CHECK_TRUE(client.Connect(backend, TC("127.0.0.1"), 1234));
		SessionClientCreateInfo sessionInfo(storage, client, logger.m_writer);
		sessionInfo.rootDir = root.data;
		SessionClient session(sessionInfo);
		for (u32 attempt = 0; attempt != 4; ++attempt)
		{
			u32 index = attempt % 2;
			ProcessImpl process(session, attempt + 1, nullptr, true);
			process.m_startInfo.applicationStr = GetSystemApplication();
			if (testCase == BinaryStagingCase::CacheApplicationBoundary && index)
				process.m_startInfo.applicationStr += TC("a");
			process.m_startInfo.application = process.m_startInfo.applicationStr.c_str();
			StringBuffer<> workingDir(root);
			if (!cacheBoundary)
				workingDir.EnsureEndsWithSlash().AppendValue(attempt); // Bypass the name lookup cache while keeping the staging directory unchanged.
			else if (testCase == BinaryStagingCase::CacheWorkingDirectoryBoundary)
				workingDir.Clear().Append(index ? TCV("ox") : TCV("x"));
			process.m_startInfo.workingDirStr = workingDir.data;
			StackBinaryWriter<128> request;
			StringBuffer<> name;
			if (aliasDirectory)
				name.Append(index ? TCV("LIBRARY/") : TCV("library/"));
			name.Append(index && !conflict && !aliasDirectory ? TCV("LIBRARY.so") : TCV("library.so"));
			// Both pairs concatenate identically without field separators, but stage distinct filenames on every platform.
			if (testCase == BinaryStagingCase::CacheApplicationBoundary)
				name.Clear().Append(index ? TCV("bc.so") : TCV("abc.so"));
			else if (testCase == BinaryStagingCase::CacheWorkingDirectoryBoundary)
				name.Clear().Append(index ? TCV("abc.s") : TCV("abc.so"));
			request.WriteString(name);
			request.WriteStringKey(StringKeyZero);
			request.WriteU16(0);
			BinaryReader reader(request.GetData(), 0, request.GetPosition());
			StackBinaryWriter<4096> response;
			CHECK_TRUE(process.HandleGetFullFileName(reader, response));
			CHECK_TRUE(process.HasFailedMessage() == (stagingConflict && index == 1));
			CHECK_TRUE(requests == (cacheBoundary ? Min(attempt + 1, 2u) : attempt + 1));
			BinaryReader result(response.GetData(), 0, response.GetPosition());
			TString realName = result.ReadString();
			CHECK_TRUE(result.ReadString() == sources[index].data);
			result.ReadU32();
			CHECK_TRUE(!result.GetLeft());
			FileAccessor file(logger, realName.c_str());
			CHECK_TRUE(file.OpenMemoryRead());
			StringView expected = contents[stagingConflict ? 0 : index];
			CHECK_TRUE(file.GetSize() == expected.count * sizeof(tchar));
			CHECK_TRUE(!memcmp(file.GetData(), expected.data, file.GetSize()));
			CHECK_TRUE(storage.copies == (stagingConflict || (CaseInsensitiveFs && !cacheBoundary) ? 1u : Min(attempt + 1, 2u)));
			#if !PLATFORM_WINDOWS
			if (aliasDirectory && attempt == 0)
			{
				StringBuffer<> alias;
				alias.AppendDir(realName.c_str());
				alias.Resize(alias.count - TCV("library").count).Append(TCV("LIBRARY"));
				if (!FileExists(logger, alias.data))
					CHECK_TRUE(symlink("library", alias.data) == 0);
			}
			#endif
		}
		return true;
	}

	UBA_TEST(LibraryLookup, StagingFileNameCase)
	{
		return CheckBinaryStagingCase(logger, testRootDir, BinaryStagingCase::FileNameCase);
	}

	UBA_TEST(LibraryLookup, StagingFileNameCaseSameContent)
	{
		return CheckBinaryStagingCase(logger, testRootDir, BinaryStagingCase::SameContent);
	}

	#if !PLATFORM_WINDOWS
	UBA_TEST(LibraryLookup, StagingAliasedDirectory)
	{
		return CaseInsensitiveFs || CheckBinaryStagingCase(logger, testRootDir, BinaryStagingCase::AliasedDirectory); // Aliasing by case only exists on case-sensitive volumes
	}
	#endif

	UBA_TEST(LibraryLookup, StagingContentConflict)
	{
		return CheckBinaryStagingCase(logger, testRootDir, BinaryStagingCase::ContentConflict);
	}

	UBA_TEST(LibraryLookup, ClientCacheApplicationBoundary)
	{
		return CheckBinaryStagingCase(logger, testRootDir, BinaryStagingCase::CacheApplicationBoundary);
	}

	UBA_TEST(LibraryLookup, ClientCacheWorkingDirectoryBoundary)
	{
		return CheckBinaryStagingCase(logger, testRootDir, BinaryStagingCase::CacheWorkingDirectoryBoundary);
	}

	static bool CheckServerFileNameCase(LoggerWithWriter& logger, const StringBufferBase& testRootDir, bool customCas, u32 pathKind = 0, bool deep = false)
	{
		Config config;
		config.AddTable(TC("Session")).AddValue(TC("CustomCasKeysEnabled"), customCas);
		return RunLocal(logger, testRootDir, config, [&](LoggerWithWriter& logger, SessionServer& session, const tchar* workingDir, const RunProcessFunction&, uintptr_t)
			{
				StringBuffer<> directory(workingDir);
				if (deep)
				{
					while (directory.count < 600)
						directory.EnsureEndsWithSlash().Append(TCV("library-search-directory"));
					CHECK_TRUE(session.GetStorage().CreateDirectory(directory.data));
					workingDir = directory.data;
				}
				StringBuffer<> files[2];
				StringView names[2] = {TCV("library.so"), TCV("LIBRARY.so")};
				CasKey keys[2];
				bool distinctFiles = true;
				for (u32 i = 0; i != 2; ++i)
				{
					if (i == 1)
					{
						StringBuffer<> caseProbe(workingDir);
						caseProbe.EnsureEndsWithSlash().Append(names[i]);
						distinctFiles = !FileExists(logger, caseProbe.data);
					}
					CHECK_TRUE(CreateTestFile(files[i], logger, ToView(workingDir), names[i], i && distinctFiles ? TCV("second") : TCV("first")));
					if (!customCas || i != 0)
						CHECK_TRUE(session.GetStorage().StoreCasFile(keys[i], files[i].data, CasKeyZero, false));
				}
				if (customCas)
				{
					const u8 emptyInputs[] = {0};
					session.SetCustomCasKeyFromTrackedInputs(files[0].data, workingDir, emptyInputs, 0);
					CHECK_TRUE(session.GetCasKeyFromTrackedInputs(keys[0], files[0].data, workingDir, emptyInputs, 0));
				}
				CHECK_TRUE(keys[0] != CasKeyZero && keys[1] != CasKeyZero);
				CHECK_TRUE((keys[0] != keys[1]) == (customCas || distinctFiles));
				NetworkBackendMemory backend(logger.m_writer);
				NetworkServer& server = session.GetServer();
				auto stop = MakeGuard([&]() { server.DisconnectClients(); backend.StopListen(); });
				CHECK_TRUE(server.StartListen(backend, 1234));
				bool ctorSuccess = true;
				NetworkClient client(ctorSuccess, logger.m_writer);
				auto disconnect = MakeGuard([&]() { client.Disconnect(); });
				CHECK_TRUE(ctorSuccess && client.Connect(backend, TC("127.0.0.1"), 1234));
				for (u32 attempt = 0; attempt != 4; ++attempt)
				{
					if (attempt == 2)
					{
						CHECK_TRUE(DeleteFileW(files[0].data));
						if (distinctFiles)
							CHECK_TRUE(DeleteFileW(files[1].data));
					}
					u32 index = attempt % 2;
					StringBuffer<> name;
					if (pathKind == 1)
						name.Append(TCV("./"));
					name.Append(names[index]);
					StackBinaryWriter<4096> writer;
					NetworkMessage msg(client, SessionServiceId, SessionMessageType_EnsureBinaryFile, writer);
					writer.WriteBool(IsLinux);
					writer.WriteBool(IsRunningArm());
					writer.WriteByte(u8(HostOperatingSystem));
					writer.WriteString(name);
					writer.WriteStringKey(StringKeyZero);
					writer.WriteString(workingDir);
					writer.WriteString(workingDir);
					if (pathKind != 2)
						writer.WriteString(pathKind == 1 ? TCV("missing") : deep ? StringView(directory) : TCV("."));
					StackBinaryReader<1024> reader;
					CHECK_TRUE(msg.Send(reader));
					CHECK_TRUE(reader.ReadCasKey() == keys[index]);
					CHECK_TRUE(reader.ReadString() == files[index].data);
					CHECK_TRUE(!reader.GetLeft());
				}
				return true;
			});
	}

	UBA_TEST_IF(LibraryLookup, ServerFileNameCase, !IsWindows)
	{
		if (CaseInsensitiveFs) // CaseInsensitiveFs is set at runtime on Mac, after test registration
			return true;
		return CheckServerFileNameCase(logger, testRootDir, false);
	}

	UBA_TEST_IF(LibraryLookup, ServerFileNameCaseCustomCas, !IsWindows)
	{
		if (CaseInsensitiveFs) // CaseInsensitiveFs is set at runtime on Mac, after test registration
			return true;
		return CheckServerFileNameCase(logger, testRootDir, true);
	}

	UBA_TEST_IF(LibraryLookup, ServerFileNameCaseCustomCasCwd, IsLinux)
	{
		return CheckServerFileNameCase(logger, testRootDir, true, 1);
	}

	UBA_TEST_IF(LibraryLookup, ServerFileNameCaseCustomCasSearch, !IsWindows)
	{
		if (CaseInsensitiveFs) // CaseInsensitiveFs is set at runtime on Mac, after test registration
			return true;
		return CheckServerFileNameCase(logger, testRootDir, true, 2);
	}
	UBA_TEST_IF(LibraryLookup, LongLoaderDirectory, IsLinux)
	{
		return CheckServerFileNameCase(logger, testRootDir, false, 0, true);
	}

	UBA_TEST_IF(LibraryLookup, LongWorkingDirectory, IsLinux)
	{
		return CheckServerFileNameCase(logger, testRootDir, false, 1, true);
	}

}
