#include "HarkenAssets.h"

#include "Misc/Parse.h"

FString UHarkenPack::FormatHex64(uint64 Value)
{
	return FString::Printf(TEXT("%016llx"), static_cast<unsigned long long>(Value));
}

bool UHarkenPack::ParseHex64(const FString& HexText, uint64& OutValue)
{
	const FString Trimmed = HexText.TrimStartAndEnd();
	if (Trimmed.IsEmpty() || Trimmed.Len() > 16)
	{
		OutValue = 0;
		return false;
	}
	for (const TCHAR Ch : Trimmed)
	{
		if (!FChar::IsHexDigit(Ch))
		{
			OutValue = 0;
			return false;
		}
	}
	OutValue = FParse::HexNumber64(*Trimmed);
	return true;
}

bool UHarkenPack::TryGetPackStableId(uint64& OutStableId) const
{
	return ParseHex64(PackStableIdHex, OutStableId) && OutStableId != 0;
}

bool UHarkenPack::TryGetInitPackStableId(uint64& OutStableId) const
{
	return ParseHex64(InitPackStableIdHex, OutStableId) && OutStableId != 0;
}

bool UHarkenPack::TryGetContentHash(uint64& OutHash) const
{
	return ParseHex64(ContentHashHex, OutHash);
}

bool UHarkenPack::TryGetInitContentHash(uint64& OutHash) const
{
	return ParseHex64(InitContentHashHex, OutHash);
}

bool UHarkenVariable::FindLabelIdByName(const FString& LabelName, FHarkenObjectId& OutLabelId) const
{
	const FString Trimmed = LabelName.TrimStartAndEnd();
	if (Trimmed.IsEmpty())
	{
		return false;
	}
	for (const FHarkenVariableLabelInfo& Label : Labels)
	{
		if (Label.DisplayName.Equals(Trimmed, ESearchCase::IgnoreCase) && Label.LabelId.IsValid())
		{
			OutLabelId = Label.LabelId;
			return true;
		}
	}
	return false;
}
