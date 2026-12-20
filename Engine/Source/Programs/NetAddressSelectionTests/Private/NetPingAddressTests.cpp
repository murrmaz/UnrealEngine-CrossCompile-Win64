// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Net/NetPing.h"
#include <catch2/catch_test_macros.hpp>

using UE::Net::ChooseClientPingAddress;
using UE::Net::AddressSelection::EAddressFamily;

namespace
{
	constexpr int32 GamePort = 7777;
	const TOptional<EAddressFamily> NoFamily;
}

TEST_CASE("Net::NetPing::ClientPingAddress::EachClientGetsTheAddressOfItsFamily", "[Net][NetPing]")
{
	const TCHAR* List = TEXT("192.0.2.1:22222,[2001:db8::1]:22222");
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv4, GamePort) == TEXT("192.0.2.1:22222"));
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv6, GamePort) == TEXT("[2001:db8::1]:22222"));

	const TCHAR* IPv6First = TEXT(" 2001:db8::1 , 192.0.2.1 ");
	CHECK(ChooseClientPingAddress(IPv6First, EAddressFamily::IPv4, GamePort) == TEXT("192.0.2.1"));
	CHECK(ChooseClientPingAddress(IPv6First, EAddressFamily::IPv6, GamePort) == TEXT("2001:db8::1"));
}

TEST_CASE("Net::NetPing::ClientPingAddress::TheFirstAddressIsChosenWhenNoneMatches", "[Net][NetPing]")
{
	CHECK(ChooseClientPingAddress(TEXT("192.0.2.1:22222"), EAddressFamily::IPv6, GamePort) == TEXT("192.0.2.1:22222"));
	CHECK(ChooseClientPingAddress(TEXT("[2001:db8::1]:22222,[2001:db8::2]:22222"), EAddressFamily::IPv4, GamePort) == TEXT("[2001:db8::1]:22222"));
}

TEST_CASE("Net::NetPing::ClientPingAddress::APortAloneIsChosenForEitherFamily", "[Net][NetPing]")
{
	const TCHAR* List = TEXT("192.0.2.1:22222,:22223");
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv4, GamePort) == TEXT("192.0.2.1:22222"));
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv6, GamePort) == TEXT(":22223"));
	CHECK(ChooseClientPingAddress(TEXT(":22223,192.0.2.1:22222"), EAddressFamily::IPv4, GamePort) == TEXT(":22223"));
}

TEST_CASE("Net::NetPing::ClientPingAddress::AnEmptyEntryIsTheGamePort", "[Net][NetPing]")
{
	const TCHAR* List = TEXT("192.0.2.1:22222,");
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv4, GamePort) == TEXT("192.0.2.1:22222"));
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv6, GamePort) == TEXT(":7777"));
	CHECK(ChooseClientPingAddress(TEXT(""), EAddressFamily::IPv4, GamePort) == TEXT(":7777"));
	CHECK(ChooseClientPingAddress(TEXT("  "), EAddressFamily::IPv6, GamePort) == TEXT(":7777"));
	CHECK(ChooseClientPingAddress(TEXT(""), EAddressFamily::IPv4, 0).IsEmpty());
}

TEST_CASE("Net::NetPing::ClientPingAddress::TextThatIsNotAnAddressIsPassedOver", "[Net][NetPing]")
{
	CHECK(ChooseClientPingAddress(TEXT("192.0.2.1,ping.example.net:22222,:22223"), EAddressFamily::IPv6, GamePort) == TEXT(":22223"));
	CHECK(ChooseClientPingAddress(TEXT("192.0.2.1,ping.example.net:22222"), EAddressFamily::IPv6, GamePort) == TEXT("192.0.2.1"));
	CHECK(ChooseClientPingAddress(TEXT("192.0.2.1,[2001:db8::1"), EAddressFamily::IPv6, GamePort) == TEXT("192.0.2.1"));
}

TEST_CASE("Net::NetPing::ClientPingAddress::AnIPv4MappedAddressIsAnIPv4Address", "[Net][NetPing]")
{
	const TCHAR* List = TEXT("[::ffff:192.0.2.1]:22222,[2001:db8::1]:22222");
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv4, GamePort) == TEXT("[::ffff:192.0.2.1]:22222"));
	CHECK(ChooseClientPingAddress(List, EAddressFamily::IPv6, GamePort) == TEXT("[2001:db8::1]:22222"));
}

TEST_CASE("Net::NetPing::ClientPingAddress::AClientWithoutAFamilyGetsTheFirstEntry", "[Net][NetPing]")
{
	CHECK(ChooseClientPingAddress(TEXT("[2001:db8::1]:22222,192.0.2.1:22222"), NoFamily, GamePort) == TEXT("[2001:db8::1]:22222"));
}
