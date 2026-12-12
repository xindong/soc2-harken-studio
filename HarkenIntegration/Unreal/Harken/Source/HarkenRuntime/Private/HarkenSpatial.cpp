#include "HarkenSpatial.h"

namespace
{
bool IsFiniteVector(const FVector& Value)
{
	return FMath::IsFinite(Value.X) && FMath::IsFinite(Value.Y) && FMath::IsFinite(Value.Z);
}

bool IsFiniteVector3f(const FVector3f& Value)
{
	return FMath::IsFinite(Value.X) && FMath::IsFinite(Value.Y) && FMath::IsFinite(Value.Z);
}
}

namespace HarkenSpatial
{
bool UnrealPositionToHarken(const FVector& UnrealPositionCm, FVector3f& OutHarkenPositionMeters)
{
	if (!IsFiniteVector(UnrealPositionCm))
	{
		return false;
	}
	OutHarkenPositionMeters = FVector3f(
		static_cast<float>(UnrealPositionCm.Y * static_cast<double>(kUnrealCentimetersToMeters)),
		static_cast<float>(UnrealPositionCm.Z * static_cast<double>(kUnrealCentimetersToMeters)),
		static_cast<float>(-UnrealPositionCm.X * static_cast<double>(kUnrealCentimetersToMeters)));
	return IsFiniteVector3f(OutHarkenPositionMeters);
}

bool HarkenPositionToUnreal(const FVector3f& HarkenPositionMeters, FVector& OutUnrealPositionCm)
{
	if (!IsFiniteVector3f(HarkenPositionMeters))
	{
		return false;
	}
	OutUnrealPositionCm = FVector(
		static_cast<double>(-HarkenPositionMeters.Z) * static_cast<double>(kMetersToUnrealCentimeters),
		static_cast<double>(HarkenPositionMeters.X) * static_cast<double>(kMetersToUnrealCentimeters),
		static_cast<double>(HarkenPositionMeters.Y) * static_cast<double>(kMetersToUnrealCentimeters));
	return IsFiniteVector(OutUnrealPositionCm);
}

bool UnrealDirectionToHarken(const FVector& UnrealDirection, FVector3f& OutHarkenUnitDirection)
{
	if (!IsFiniteVector(UnrealDirection))
	{
		return false;
	}
	const FVector UnitUe = UnrealDirection.GetSafeNormal(UE_SMALL_NUMBER);
	if (UnitUe.IsNearlyZero(UE_SMALL_NUMBER))
	{
		return false;
	}
	OutHarkenUnitDirection = FVector3f(
		static_cast<float>(UnitUe.Y),
		static_cast<float>(UnitUe.Z),
		static_cast<float>(-UnitUe.X));
	OutHarkenUnitDirection = OutHarkenUnitDirection.GetSafeNormal(UE_SMALL_NUMBER);
	return !OutHarkenUnitDirection.IsNearlyZero(UE_SMALL_NUMBER) && IsFiniteVector3f(OutHarkenUnitDirection);
}

bool HarkenDirectionToUnreal(const FVector3f& HarkenDirection, FVector& OutUnrealUnitDirection)
{
	if (!IsFiniteVector3f(HarkenDirection))
	{
		return false;
	}
	const FVector3f UnitHk = HarkenDirection.GetSafeNormal(UE_SMALL_NUMBER);
	if (UnitHk.IsNearlyZero(UE_SMALL_NUMBER))
	{
		return false;
	}
	OutUnrealUnitDirection = FVector(
		static_cast<double>(-UnitHk.Z),
		static_cast<double>(UnitHk.X),
		static_cast<double>(UnitHk.Y));
	OutUnrealUnitDirection = OutUnrealUnitDirection.GetSafeNormal(UE_SMALL_NUMBER);
	return !OutUnrealUnitDirection.IsNearlyZero(UE_SMALL_NUMBER) && IsFiniteVector(OutUnrealUnitDirection);
}

bool UnrealTransformToHarkenBasis(const FTransform& UnrealTransform,
	FVector3f& OutPositionMeters, FVector3f& OutForwardUnit, FVector3f& OutUpUnit)
{
	if (!UnrealPositionToHarken(UnrealTransform.GetLocation(), OutPositionMeters))
	{
		return false;
	}

	const FQuat Rotation = UnrealTransform.GetRotation();
	if (!FMath::IsFinite(Rotation.X) || !FMath::IsFinite(Rotation.Y) ||
		!FMath::IsFinite(Rotation.Z) || !FMath::IsFinite(Rotation.W))
	{
		return false;
	}
	const FQuat UnitRotation = Rotation.GetNormalized(UE_SMALL_NUMBER);
	const FVector UeForward = UnitRotation.GetAxisX();
	const FVector UeUp = UnitRotation.GetAxisZ();

	if (!UnrealDirectionToHarken(UeForward, OutForwardUnit))
	{
		OutForwardUnit = FVector3f(0.0f, 0.0f, -1.0f);
	}
	if (!UnrealDirectionToHarken(UeUp, OutUpUnit))
	{
		OutUpUnit = FVector3f(0.0f, 1.0f, 0.0f);
	}

	// Re-orthogonalize Up against Forward so Vn_SetListener never receives collinear vectors.
	FVector3f OrthoUp = OutUpUnit - OutForwardUnit * FVector3f::DotProduct(OutUpUnit, OutForwardUnit);
	if (!OrthoUp.Normalize(UE_SMALL_NUMBER))
	{
		const FVector3f Fallback = FMath::Abs(OutForwardUnit.Y) < 0.9f
			? FVector3f(0.0f, 1.0f, 0.0f)
			: FVector3f(1.0f, 0.0f, 0.0f);
		OrthoUp = (Fallback - OutForwardUnit * FVector3f::DotProduct(Fallback, OutForwardUnit)).GetSafeNormal();
	}
	OutUpUnit = OrthoUp;
	return IsFiniteVector3f(OutForwardUnit) && IsFiniteVector3f(OutUpUnit);
}
}

FVector UHarkenSpatialLibrary::UnrealPositionToHarken(const FVector& UnrealPositionCm)
{
	FVector3f Result = FVector3f::ZeroVector;
	if (!HarkenSpatial::UnrealPositionToHarken(UnrealPositionCm, Result))
	{
		return FVector::ZeroVector;
	}
	return FVector(Result.X, Result.Y, Result.Z);
}

FVector UHarkenSpatialLibrary::HarkenPositionToUnreal(const FVector& HarkenPositionMeters)
{
	FVector Result = FVector::ZeroVector;
	if (!HarkenSpatial::HarkenPositionToUnreal(
		FVector3f(static_cast<float>(HarkenPositionMeters.X), static_cast<float>(HarkenPositionMeters.Y), static_cast<float>(HarkenPositionMeters.Z)),
		Result))
	{
		return FVector::ZeroVector;
	}
	return Result;
}

FVector UHarkenSpatialLibrary::UnrealDirectionToHarken(const FVector& UnrealDirection)
{
	FVector3f Result = FVector3f::ZeroVector;
	if (!HarkenSpatial::UnrealDirectionToHarken(UnrealDirection, Result))
	{
		return FVector::ZeroVector;
	}
	return FVector(Result.X, Result.Y, Result.Z);
}

FVector UHarkenSpatialLibrary::HarkenDirectionToUnreal(const FVector& HarkenDirection)
{
	FVector Result = FVector::ZeroVector;
	if (!HarkenSpatial::HarkenDirectionToUnreal(
		FVector3f(static_cast<float>(HarkenDirection.X), static_cast<float>(HarkenDirection.Y), static_cast<float>(HarkenDirection.Z)),
		Result))
	{
		return FVector::ZeroVector;
	}
	return Result;
}
