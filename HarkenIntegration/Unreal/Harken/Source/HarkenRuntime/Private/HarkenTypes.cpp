#include "HarkenTypes.h"

#include "Misc/Guid.h"

FHarkenObjectId::FHarkenObjectId(const FString& InId)
{
	uint64 High = 0;
	uint64 Low = 0;
	if (ParseParts(InId, High, Low))
	{
		CanonicalId = FormatParts(High, Low);
	}
	else
	{
		CanonicalId = InId.TrimStartAndEnd();
	}
}

bool FHarkenObjectId::IsValid() const
{
	uint64 High = 0;
	uint64 Low = 0;
	return TryToParts(High, Low);
}

bool FHarkenObjectId::TryToParts(uint64& OutHigh, uint64& OutLow) const
{
	return ParseParts(CanonicalId, OutHigh, OutLow);
}

FString FHarkenObjectId::ToCanonicalString() const
{
	uint64 High = 0;
	uint64 Low = 0;
	if (TryToParts(High, Low))
	{
		return FormatParts(High, Low);
	}
	return CanonicalId;
}

bool FHarkenObjectId::operator==(const FHarkenObjectId& Other) const
{
	uint64 LeftHigh = 0;
	uint64 LeftLow = 0;
	uint64 RightHigh = 0;
	uint64 RightLow = 0;
	if (TryToParts(LeftHigh, LeftLow) && Other.TryToParts(RightHigh, RightLow))
	{
		return LeftHigh == RightHigh && LeftLow == RightLow;
	}
	return CanonicalId.Equals(Other.CanonicalId, ESearchCase::IgnoreCase);
}

bool FHarkenObjectId::ParseParts(const FString& Text, uint64& OutHigh, uint64& OutLow)
{
	FGuid Guid;
	if (!FGuid::Parse(Text.TrimStartAndEnd(), Guid) || !Guid.IsValid())
	{
		OutHigh = 0;
		OutLow = 0;
		return false;
	}
	// Explicit field-wise packing; never memcpy onto FGuid.
	OutHigh = (static_cast<uint64>(Guid.A) << 32) | static_cast<uint64>(Guid.B);
	OutLow = (static_cast<uint64>(Guid.C) << 32) | static_cast<uint64>(Guid.D);
	return (OutHigh != 0 || OutLow != 0);
}

FString FHarkenObjectId::FormatParts(uint64 High, uint64 Low)
{
	const uint32 Part0 = static_cast<uint32>((High >> 32) & 0xFFFFFFFFull);
	const uint32 Part1 = static_cast<uint32>((High >> 16) & 0xFFFFull);
	const uint32 Part2 = static_cast<uint32>(High & 0xFFFFull);
	const uint32 Part3 = static_cast<uint32>((Low >> 48) & 0xFFFFull);
	const uint64 Part4 = Low & 0xFFFFFFFFFFFFull;
	return FString::Printf(TEXT("%08x-%04x-%04x-%04x-%012llx"),
		Part0, Part1, Part2, Part3, static_cast<unsigned long long>(Part4));
}

FHarkenObjectId FHarkenObjectId::FromParts(uint64 High, uint64 Low)
{
	FHarkenObjectId Result;
	if (High != 0 || Low != 0)
	{
		Result.CanonicalId = FormatParts(High, Low);
	}
	return Result;
}

FHarkenObjectId FHarkenObjectId::MasterBusId()
{
	return FromParts(0ull, 1ull);
}
