#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"

#include "HarkenSpatial.generated.h"

// Single-point coordinate conversion between Unreal Engine and Harken Core.
//
// Unreal Engine: Left-Handed, Z-up, +X Forward, +Y Right, +Z Up, centimeters.
// Harken Core:   Right-Handed, Y-up, -Z Forward, +X Right, +Y Up, meters
//                (panning right = normalize(forward x up)).
//
// Mapping UE (Ux, Uy, Uz) -> Harken (Hx, Hy, Hz):
//   Position (cm -> m): Hx = +Uy * 0.01, Hy = +Uz * 0.01, Hz = -Ux * 0.01
//   Direction (unit):   Hx = +Uy,        Hy = +Uz,        Hz = -Ux (normalized, unscaled)
namespace HarkenSpatial
{
	inline constexpr float kUnrealCentimetersToMeters = 0.01f;
	inline constexpr float kMetersToUnrealCentimeters = 100.0f;

	HARKENRUNTIME_API bool UnrealPositionToHarken(const FVector& UnrealPositionCm, FVector3f& OutHarkenPositionMeters);
	HARKENRUNTIME_API bool HarkenPositionToUnreal(const FVector3f& HarkenPositionMeters, FVector& OutUnrealPositionCm);

	HARKENRUNTIME_API bool UnrealDirectionToHarken(const FVector& UnrealDirection, FVector3f& OutHarkenUnitDirection);
	HARKENRUNTIME_API bool HarkenDirectionToUnreal(const FVector3f& HarkenDirection, FVector& OutUnrealUnitDirection);

	HARKENRUNTIME_API bool UnrealTransformToHarkenBasis(const FTransform& UnrealTransform,
		FVector3f& OutPositionMeters, FVector3f& OutForwardUnit, FVector3f& OutUpUnit);
}

UCLASS()
class HARKENRUNTIME_API UHarkenSpatialLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	UFUNCTION(BlueprintPure, Category = "Harken|Spatial")
	static FVector UnrealPositionToHarken(const FVector& UnrealPositionCm);

	UFUNCTION(BlueprintPure, Category = "Harken|Spatial")
	static FVector HarkenPositionToUnreal(const FVector& HarkenPositionMeters);

	UFUNCTION(BlueprintPure, Category = "Harken|Spatial")
	static FVector UnrealDirectionToHarken(const FVector& UnrealDirection);

	UFUNCTION(BlueprintPure, Category = "Harken|Spatial")
	static FVector HarkenDirectionToUnreal(const FVector& HarkenDirection);
};
