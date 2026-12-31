// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/Traceparent.h"
#include "TestHarness.h"
#include "Templates/Tuple.h"
#include "TraceTestValues.h"

namespace UE::Online::Trace
{

namespace
{
	/** Takes headers the way IHttpRequest does. */
	class FFakeHttpRequest
	{
	public:
		void SetHeader(const FString& HeaderName, const FString& HeaderValue)
		{
			Headers.Emplace(HeaderName, HeaderValue);
		}

		TArray<TPair<FString, FString>> Headers;
	};

	/** Takes headers as FStringView, the other form InjectTraceparent accepts. */
	class FFakeViewRequest
	{
	public:
		void SetHeader(const FStringView HeaderName, const FStringView HeaderValue)
		{
			LastName = FString(HeaderName);
			LastValue = FString(HeaderValue);
			++NumHeadersSet;
		}

		FString LastName;
		FString LastValue;
		int32 NumHeadersSet = 0;
	};
}

TEST_CASE("InjectTraceparent - sets the traceparent header for a valid context", "[OnlineTracing][Inject]")
{
	SECTION("Sampled.")
	{
		FFakeHttpRequest Request;
		InjectTraceparent(Request, TestValues::MakeExampleContext(ETraceFlags::Sampled));
		REQUIRE(Request.Headers.Num() == 1);
		CHECK(Request.Headers[0].Key.Equals(TEXT("traceparent"), ESearchCase::CaseSensitive));
		CHECK(Request.Headers[0].Value.Equals(TEXT("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"), ESearchCase::CaseSensitive));
	}

	SECTION("Not sampled, through a request that takes views.")
	{
		FFakeViewRequest Request;
		InjectTraceparent(Request, TestValues::MakeExampleContext(ETraceFlags::None));
		CHECK(Request.NumHeadersSet == 1);
		CHECK(Request.LastName.Equals(TEXT("traceparent"), ESearchCase::CaseSensitive));
		CHECK(Request.LastValue.Equals(TEXT("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00"), ESearchCase::CaseSensitive));
	}
}

TEST_CASE("InjectTraceparent - sets nothing for an invalid context", "[OnlineTracing][Inject]")
{
	FFakeHttpRequest Request;
	InjectTraceparent(Request, FSpanContext());
	InjectTraceparent(Request, FSpanContext(TestValues::MakeExampleTraceId(), FSpanId(), ETraceFlags::Sampled));
	InjectTraceparent(Request, FSpanContext(FTraceId(), TestValues::MakeExampleSpanId(), ETraceFlags::Sampled));
	CHECK(Request.Headers.IsEmpty());
}

TEST_CASE("InjectTraceparent - a reused request takes the latest valid context, and keeps it for an invalid one", "[OnlineTracing][Inject]")
{
	FFakeViewRequest Request;
	InjectTraceparent(Request, TestValues::MakeExampleContext(ETraceFlags::Sampled));
	InjectTraceparent(Request, TestValues::MakeExampleContext(ETraceFlags::None));
	CHECK(Request.NumHeadersSet == 2);
	CHECK(Request.LastValue.Equals(TEXT("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00"), ESearchCase::CaseSensitive));

	InjectTraceparent(Request, FSpanContext());
	CHECK(Request.NumHeadersSet == 2);
	CHECK(Request.LastValue.Equals(TEXT("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-00"), ESearchCase::CaseSensitive));
}

} // UE::Online::Trace
