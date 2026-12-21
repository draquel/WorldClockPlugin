// Copyright Daniel Raquel. All Rights Reserved.

#include "DayNightController.h"
#include "WorldClock.h"
#include "WorldClockConsole.h"
#include "WorldClockMath.h"
#include "WorldClockSettings.h"
#include "WorldClockSubsystem.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/PostProcessComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "Engine/DirectionalLight.h"
#include "Engine/ExponentialHeightFog.h"
#include "Engine/SkyLight.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "Camera/PlayerCameraManager.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"

namespace
{
	void SetCurve(FRuntimeFloatCurve& Curve, std::initializer_list<TPair<float, float>> Keys)
	{
		FRichCurve* Rich = Curve.GetRichCurve();
		Rich->Reset();
		for (const TPair<float, float>& Key : Keys)
		{
			Rich->AddKey(Key.Key, Key.Value);
		}
		Rich->AutoSetTangents();
	}
}

bool FDayNightModifiers::IsIdentity() const
{
	return SunIntensityScale == 1.0f && SkyLightIntensityScale == 1.0f && FogDensityScale == 1.0f && FogTint.Equals(FLinearColor::White)
		&& CloudCoverage < 0.0f && CloudDensity < 0.0f && LightningFlash <= 0.0f;
}

ADayNightController::ADayNightController()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	bReplicates = false; // every machine drives its own lights from the synchronised clock
	USceneComponent* Root = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	SetRootComponent(Root);

	// Night keeps a faint moon (about 1/120 of the authored sun), the sky light a little ambient.
	SetCurve(SunIntensityByDaylight, { {0.0f, 0.0083f}, {0.15f, 0.05f}, {0.5f, 0.55f}, {1.0f, 1.0f} });
	SetCurve(SkyLightIntensityByDaylight, { {0.0f, 0.12f}, {0.3f, 0.45f}, {1.0f, 1.0f} });
	SetCurve(FogDensityByDaylight, { {0.0f, 1.6f}, {0.5f, 1.2f}, {1.0f, 1.0f} });
	// About 3.5 stops under the daytime exposure at night; twilight sits between.
	SetCurve(ExposureBiasByDaylight, { {0.0f, -3.5f}, {0.25f, -1.5f}, {1.0f, 0.0f} });

	ExposurePostProcess = CreateDefaultSubobject<UPostProcessComponent>(TEXT("ExposurePostProcess"));
	ExposurePostProcess->SetupAttachment(Root);
	ExposurePostProcess->bUnbound = true;
	ExposurePostProcess->Priority = 100.0f; // after the map's own volumes, so the bias stacks on their result
	ExposurePostProcess->BlendWeight = 1.0f;
	ExposurePostProcess->Settings.bOverride_AutoExposureBias = true;
	ExposurePostProcess->Settings.AutoExposureBias = 0.0f;

	// Planets (spherical Phase 6, WM-BP10): weighted in by altitude, the histogram meters the brightest part of the view.
	SpaceExposurePostProcess = CreateDefaultSubobject<UPostProcessComponent>(TEXT("SpaceExposurePostProcess"));
	SpaceExposurePostProcess->SetupAttachment(Root);
	SpaceExposurePostProcess->bUnbound = true;
	SpaceExposurePostProcess->Priority = 101.0f;
	SpaceExposurePostProcess->BlendWeight = 0.0f;
	SpaceExposurePostProcess->bEnabled = false;
}

void ADayNightController::BeginPlay()
{
	Super::BeginPlay();
	if (bAutoFindTargets)
	{
		FindTargets();
	}
	CaptureAuthoredValues();
	UE_LOG(LogWorldClock, Log, TEXT("DayNightController: sun=%s sky=%s fog=%s mpc=%s"), *GetNameSafe(SunLight), *GetNameSafe(SkyLight),
		*GetNameSafe(HeightFog), *GetNameSafe(ParameterCollection));
}

void ADayNightController::FindTargets()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	if (!SunLight)
	{
		for (TActorIterator<ADirectionalLight> It(World); It; ++It) { SunLight = *It; break; }
	}
	if (!SkyLight)
	{
		for (TActorIterator<ASkyLight> It(World); It; ++It) { SkyLight = *It; break; }
	}
	if (!HeightFog)
	{
		for (TActorIterator<AExponentialHeightFog> It(World); It; ++It) { HeightFog = *It; break; }
	}
	if (!SkyAtmosphereActor)
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (It->FindComponentByClass<USkyAtmosphereComponent>())
			{
				SkyAtmosphereActor = *It;
				break;
			}
		}
	}
	if (CloudLayers.Num() == 0)
	{
		for (TActorIterator<AVolumetricCloud> It(World); It; ++It)
		{
			if (UVolumetricCloudComponent* Cloud = It->FindComponentByClass<UVolumetricCloudComponent>())
			{
				CloudLayers.Add(Cloud);
			}
		}
	}
}

bool ADayNightController::GetCameraLocation(FVector& OutLocation) const
{
	const UWorld* World = GetWorld();
	const APlayerController* PC = World ? World->GetFirstPlayerController() : nullptr;
	if (PC && PC->PlayerCameraManager)
	{
		OutLocation = PC->PlayerCameraManager->GetCameraLocation();
		return true;
	}
	return GetViewerLocation(OutLocation);
}

float ADayNightController::ComputePlanetSkyScale(float SeaRadiusKm, float TerrainTopKm, float AuthoredHeightKm, float OverTerrain)
{
	constexpr float EarthRadiusKm = 6360.0f;
	const float ByRadius = SeaRadiusKm / EarthRadiusKm;
	const float ByTerrain = AuthoredHeightKm > 0.0f ? FMath::Max(OverTerrain, 1.0f) * FMath::Max(TerrainTopKm, 0.0f) / AuthoredHeightKm : 0.0f;
	return FMath::Clamp(FMath::Max(ByRadius, ByTerrain), 1.0e-4f, 1.0f);
}

FWorldClockCloudLayer FWorldClockCloudLayer::FromComponent(const UVolumetricCloudComponent& Cloud)
{
	FWorldClockCloudLayer Layer;
	Layer.BottomKm = Cloud.LayerBottomAltitude;
	Layer.HeightKm = Cloud.LayerHeight;
	Layer.TracingStartMaxDistanceKm = Cloud.TracingStartMaxDistance;
	Layer.TracingStartDistanceFromCameraKm = Cloud.TracingStartDistanceFromCamera;
	Layer.TracingMaxDistanceKm = Cloud.TracingMaxDistance;
	Layer.ShadowTracingDistanceKm = Cloud.ShadowTracingDistance;
	return Layer;
}

void FWorldClockCloudLayer::ApplyTo(UVolumetricCloudComponent& Cloud) const
{
	Cloud.SetLayerBottomAltitude(BottomKm);
	Cloud.SetLayerHeight(HeightKm);
	Cloud.SetTracingStartMaxDistance(TracingStartMaxDistanceKm);
	Cloud.SetTracingStartDistanceFromCamera(TracingStartDistanceFromCameraKm);
	Cloud.SetTracingMaxDistance(TracingMaxDistanceKm);
	Cloud.SetShadowTracingDistance(ShadowTracingDistanceKm);
}

FWorldClockCloudLayer ADayNightController::ComputePlanetCloudLayer(const FWorldClockCloudLayer& Authored, float SkyScale, float TerrainTopKm, float FloorOverTerrain)
{
	const float K = FMath::Clamp(SkyScale, 1.0e-4f, 1.0f);
	FWorldClockCloudLayer Layer;
	Layer.BottomKm = FMath::Max(FMath::Max(Authored.BottomKm, 0.0f) * K, FMath::Max(FloorOverTerrain, 1.0f) * FMath::Max(TerrainTopKm, 0.0f));
	Layer.HeightKm = FMath::Max(Authored.HeightKm, 0.0f) * K;
	// The distances along a ray, like the aerial perspective's: the layer is K as thick, so K the length holds as many samples per km.
	Layer.TracingStartMaxDistanceKm = FMath::Max(Authored.TracingStartMaxDistanceKm, 0.0f) * K;
	Layer.TracingStartDistanceFromCameraKm = FMath::Max(Authored.TracingStartDistanceFromCameraKm, 0.0f) * K;
	Layer.TracingMaxDistanceKm = FMath::Max(Authored.TracingMaxDistanceKm, 0.0f) * K;
	Layer.ShadowTracingDistanceKm = FMath::Max(Authored.ShadowTracingDistanceKm, 0.0f) * K;
	return Layer;
}

bool ADayNightController::ShouldDrawPlanetClouds(float SeaRadiusKm, float MinRadiusKm)
{
	return SeaRadiusKm >= FMath::Max(MinRadiusKm, 0.0f);
}

bool ADayNightController::ShouldShadowPlanetAtmosphere(float SkyScale, float MaxDensity)
{
	// The scattering is divided by the scale, so the air near the ground is 1 / scale times as dense as the authored.
	return SkyScale * FMath::Max(MaxDensity, 1.0f) >= 1.0f;
}

float ADayNightController::ComputeSpaceExposureWeight(float AltitudeKm, float AtmosphereHeightKm)
{
	if (AtmosphereHeightKm <= 0.0f)
	{
		return 0.0f;
	}
	return FMath::SmoothStep(0.5f * AtmosphereHeightKm, 1.5f * AtmosphereHeightKm, AltitudeKm);
}

float ADayNightController::ComputeEnclosedFogScale(float Enclosure, float ScaleAtFull)
{
	return FMath::Lerp(1.0f, ScaleAtFull, FMath::Clamp(Enclosure, 0.0f, 1.0f));
}

float ADayNightController::ComputeEnclosedExposureBias(float DaylightBias, float UndergroundBias, float Enclosure)
{
	return FMath::Lerp(DaylightBias, UndergroundBias, FMath::Clamp(Enclosure, 0.0f, 1.0f));
}

float ADayNightController::ComputeEnclosedMinEV100(float OpenMinEV100, float UndergroundMinEV100, float Enclosure)
{
	return FMath::Lerp(OpenMinEV100, UndergroundMinEV100, FMath::Clamp(Enclosure, 0.0f, 1.0f));
}

bool ADayNightController::GetViewerLocation(FVector& OutLocation) const
{
	const UWorld* World = GetWorld();
	const APlayerController* PC = World ? World->GetFirstPlayerController() : nullptr;
	if (!PC)
	{
		return false;
	}
	if (const APawn* Pawn = PC->GetPawn())
	{
		OutLocation = Pawn->GetActorLocation();
		return true;
	}
	if (PC->PlayerCameraManager)
	{
		OutLocation = PC->PlayerCameraManager->GetCameraLocation();
		return true;
	}
	return false;
}

void ADayNightController::ApplyPlanetSky(const UWorldClockSubsystem& Clock)
{
	if (bPlanetSkyApplied)
	{
		return;
	}
	bPlanetSkyApplied = true;
	USkyAtmosphereComponent* Sky = SkyAtmosphereActor ? SkyAtmosphereActor->FindComponentByClass<USkyAtmosphereComponent>() : nullptr;
	PlanetSkyScale = 1.0f;
	PlanetAtmosphereHeightKm = 0.0f;
	if (Sky)
	{
		// The engine's sky is already a sphere around a planet: tell it where the planet is (BottomRadius in km).
		Sky->SetMobility(EComponentMobility::Movable);
		Sky->TransformMode = ESkyAtmosphereTransformMode::PlanetCenterAtComponentTransform;
		Sky->SetWorldLocation(Clock.GetPlanetCenter());
		const float SeaRadiusKm = FMath::Max(Clock.GetPlanetSeaRadius() / 100000.0f, 0.1f);
		Sky->SetBottomRadius(SeaRadiusKm);
		// Scaled to the planet (spherical Phase 6, WM-BP10): the heights by K, the coefficients by 1 / K, so a column of air
		// (and the aerial perspective over a distance, its distance scaled by K) holds what the authored one holds.
		if (bScalePlanetSky)
		{
			const float K = ComputePlanetSkyScale(SeaRadiusKm, Clock.GetPlanetTerrainTop() / 100000.0f, Sky->AtmosphereHeight, PlanetAtmosphereOverTerrain);
			PlanetSkyScale = K;
			Sky->SetAtmosphereHeight(Sky->AtmosphereHeight * K);
			Sky->SetRayleighExponentialDistribution(Sky->RayleighExponentialDistribution * K);
			Sky->SetMieExponentialDistribution(Sky->MieExponentialDistribution * K);
			Sky->SetRayleighScatteringScale(Sky->RayleighScatteringScale / K);
			Sky->SetMieScatteringScale(Sky->MieScatteringScale / K);
			Sky->SetMieAbsorptionScale(Sky->MieAbsorptionScale / K);
			Sky->SetOtherAbsorptionScale(Sky->OtherAbsorptionScale / K);
			Sky->OtherTentDistribution.TipAltitude *= K;
			Sky->OtherTentDistribution.Width *= K;
			Sky->SetAerialPespectiveViewDistanceScale(Sky->AerialPespectiveViewDistanceScale * K);
		}
		PlanetAtmosphereHeightKm = Sky->AtmosphereHeight;
		Sky->MarkRenderStateDirty();
	}
	int32 Hidden = 0;
	int32 Clouds = 0;
	HiddenCloudLayers = 0;
	FWorldClockCloudLayer CloudLayer;
	CloudLayer.BottomKm = CloudLayer.HeightKm = 0.0f;
	const bool bDrawClouds = ShouldDrawPlanetClouds(Clock.GetPlanetSeaRadius() / 100000.0f, PlanetCloudMinRadiusKm);
	if (UWorld* World = GetWorld())
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (!ZUpSkyTag.IsNone() && It->ActorHasTag(ZUpSkyTag))
			{
				It->SetActorHiddenInGame(true);
				++Hidden;
			}
			UVolumetricCloudComponent* Cloud = It->FindComponentByClass<UVolumetricCloudComponent>();
			if (!Cloud)
			{
				continue;
			}
			// The cloud layers' altitudes are over the atmosphere's ground: scaled with it (WM-BP10), their tracing too (VP1-O1).
			if (Sky && bScalePlanetSky)
			{
				CloudLayer = ComputePlanetCloudLayer(FWorldClockCloudLayer::FromComponent(*Cloud), PlanetSkyScale, Clock.GetPlanetTerrainTop() / 100000.0f, PlanetCloudFloorOverTerrain);
				CloudLayer.ApplyTo(*Cloud);
				++Clouds;
			}
			// A small planet draws none (D-VP1).
			if (!bDrawClouds && Cloud->IsVisible())
			{
				Cloud->SetVisibility(false);
				++HiddenCloudLayers;
			}
		}
	}
	if (HeightFog)
	{
		HeightFog->SetActorHiddenInGame(true);
		if (UExponentialHeightFogComponent* Fog = HeightFog->GetComponent())
		{
			Fog->SetVisibility(false);
		}
	}
	UE_LOG(LogWorldClock, Log, TEXT("DayNightController: planet sky: atmosphere %s at %s (ground %.3f km, %.3f km high, scale %.4f of the authored), %d cloud layer(s) scaled (%.3f to %.3f km, traced %.2f km, shadows %.2f km, from %.1f km), %d cloud layer(s) hidden (planets under %.1f km), %d Z-up sky actor(s) hidden, height fog %s."),
		*GetNameSafe(SkyAtmosphereActor), *Clock.GetPlanetCenter().ToCompactString(), Clock.GetPlanetSeaRadius() / 100000.0f,
		PlanetAtmosphereHeightKm, PlanetSkyScale, Clouds, CloudLayer.BottomKm, CloudLayer.BottomKm + CloudLayer.HeightKm, CloudLayer.TracingMaxDistanceKm,
		CloudLayer.ShadowTracingDistanceKm, CloudLayer.TracingStartMaxDistanceKm, HiddenCloudLayers, PlanetCloudMinRadiusKm, Hidden, HeightFog ? TEXT("hidden") : TEXT("none"));
}

void ADayNightController::ApplySpaceExposure(const UWorldClockSubsystem& Clock)
{
	if (!SpaceExposurePostProcess)
	{
		return;
	}
	FVector Camera;
	const bool bActive = bPlanetSpaceExposure && PlanetAtmosphereHeightKm > 0.0f && GetCameraLocation(Camera);
	SpaceExposureWeight = bActive
		? ComputeSpaceExposureWeight(static_cast<float>((FVector::Dist(Camera, Clock.GetPlanetCenter()) - Clock.GetPlanetSeaRadius()) / 100000.0), PlanetAtmosphereHeightKm)
		: 0.0f;
	SpaceExposurePostProcess->bEnabled = SpaceExposureWeight > 0.0f;
	SpaceExposurePostProcess->BlendWeight = SpaceExposureWeight;
	SpaceExposurePostProcess->Settings.bOverride_AutoExposureLowPercent = true;
	SpaceExposurePostProcess->Settings.AutoExposureLowPercent = SpaceExposureLowPercent;
	SpaceExposurePostProcess->Settings.bOverride_AutoExposureHighPercent = true;
	SpaceExposurePostProcess->Settings.AutoExposureHighPercent = FMath::Max(SpaceExposureHighPercent, SpaceExposureLowPercent);
}

void ADayNightController::ApplyPlanetSkyLight(const FVector* Viewer)
{
	USkyLightComponent* Comp = SkyLight ? SkyLight->GetLightComponent() : nullptr;
	if (!Comp)
	{
		return;
	}
	const bool bEnabled = bPlanetSkyLightAtViewer;
	const bool bMovable = Comp->Mobility == EComponentMobility::Movable;
	UE_CLOG(bEnabled && !bMovable && !bWarnedSkyLightNotMovable, LogWorldClock, Warning,
		TEXT("DayNightController: the sky light %s is not movable, so it cannot follow the viewer on a planet."), *GetNameSafe(SkyLight));
	bWarnedSkyLightNotMovable |= bEnabled && !bMovable;

	if (bEnabled && bMovable && Viewer)
	{
		if (!bSkyLightAtViewerApplied)
		{
			bSkyLightAtViewerApplied = true;
			AuthoredSkyLightLocation = SkyLight->GetActorLocation();
			bAuthoredLowerHemisphereIsBlack = Comp->bLowerHemisphereIsBlack;
			// "Lower" is world -Z: on a planet that can be half the sky. The atmosphere draws the planet's ground under the
			// local horizon, so the captured sky serves the whole sphere.
			if (Comp->bLowerHemisphereIsBlack)
			{
				Comp->bLowerHemisphereIsBlack = false;
				Comp->MarkRenderStateDirty();
			}
			UE_LOG(LogWorldClock, Log, TEXT("DayNightController: planet sky light %s follows the camera (it was at %s)."),
				*GetNameSafe(SkyLight), *AuthoredSkyLightLocation.ToCompactString());
		}
		if (!SkyLight->GetActorLocation().Equals(*Viewer, 1.0))
		{
			SkyLight->SetActorLocation(*Viewer);
		}
	}
	else if (bSkyLightAtViewerApplied && !bEnabled)
	{
		bSkyLightAtViewerApplied = false;
		SkyLight->SetActorLocation(AuthoredSkyLightLocation);
		if (Comp->bLowerHemisphereIsBlack != bAuthoredLowerHemisphereIsBlack)
		{
			Comp->bLowerHemisphereIsBlack = bAuthoredLowerHemisphereIsBlack;
			Comp->MarkRenderStateDirty();
		}
		UE_LOG(LogWorldClock, Log, TEXT("DayNightController: planet sky light %s back at %s."), *GetNameSafe(SkyLight), *AuthoredSkyLightLocation.ToCompactString());
	}
}

void ADayNightController::ApplyPlanetAtmosphereShadows()
{
	UDirectionalLightComponent* Comp = SunLight ? Cast<UDirectionalLightComponent>(SunLight->GetLightComponent()) : nullptr;
	if (!Comp)
	{
		return;
	}
	if (!bAuthoredAtmosphereShadowsCaptured)
	{
		bAuthoredAtmosphereShadowsCaptured = true;
		bAuthoredCastShadowsOnAtmosphere = Comp->bCastShadowsOnAtmosphere;
	}
	const bool bWanted = bAuthoredCastShadowsOnAtmosphere && (!bLimitPlanetAtmosphereShadows || ShouldShadowPlanetAtmosphere(PlanetSkyScale, PlanetAtmosphereShadowMaxDensity));
	bAtmosphereShadowsLimited = bAuthoredCastShadowsOnAtmosphere && !bWanted;
	if (Comp->bCastShadowsOnAtmosphere != bWanted)
	{
		// No setter: the proxy copies the flag when it is created.
		Comp->bCastShadowsOnAtmosphere = bWanted;
		Comp->MarkRenderStateDirty();
		UE_LOG(LogWorldClock, Log, TEXT("DayNightController: the sun %s shadows on the atmosphere (the planet's scaled air %.0f times as dense as authored near the ground, the limit %.1f; bLimitPlanetAtmosphereShadows %d)."),
			bWanted ? TEXT("casts") : TEXT("casts no"), 1.0f / FMath::Max(PlanetSkyScale, 1.0e-4f), PlanetAtmosphereShadowMaxDensity,
			bLimitPlanetAtmosphereShadows ? 1 : 0);
	}
}

void ADayNightController::CaptureAuthoredValues()
{
	if (bCaptured)
	{
		return;
	}
	// ALight::GetLightComponent, not ADirectionalLight::GetComponent: that one is editor-only (a packaged game does not compile)
	if (const UDirectionalLightComponent* Comp = SunLight ? Cast<UDirectionalLightComponent>(SunLight->GetLightComponent()) : nullptr)
	{
		AuthoredSunIntensity = Comp->Intensity;
	}
	if (SkyLight && SkyLight->GetLightComponent())
	{
		AuthoredSkyLightIntensity = SkyLight->GetLightComponent()->Intensity;
	}
	if (HeightFog && HeightFog->GetComponent())
	{
		AuthoredFogDensity = HeightFog->GetComponent()->FogDensity;
	}
	bCaptured = true;
}

FLinearColor ADayNightController::SunColorFor(float Daylight, float ElevationDegrees, const FLinearColor& Night, const FLinearColor& Day, const FLinearColor& Horizon)
{
	const FLinearColor Base = FMath::Lerp(Night, Day, FMath::Clamp(Daylight, 0.0f, 1.0f));
	// Warm tint while the sun sits within 12 degrees of the horizon (above it), strongest right at the horizon.
	const float HorizonBlend = (ElevationDegrees >= -2.0f && ElevationDegrees <= 12.0f)
		? 1.0f - FMath::Clamp(ElevationDegrees / 12.0f, 0.0f, 1.0f)
		: 0.0f;
	return FMath::Lerp(Base, Horizon, HorizonBlend * FMath::Clamp(Daylight * 2.0f, 0.0f, 1.0f));
}

void ADayNightController::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	const UWorldClockSubsystem* Clock = UWorldClockSubsystem::Get(this);
	if (!Clock)
	{
		return;
	}
	Apply(*Clock);
}

void ADayNightController::Apply(const UWorldClockSubsystem& Clock)
{
	const UWorldClockSettings* S = UWorldClockSettings::Get();
	// On a planet the light is the sun's true elevation where the player stands, the hour the local one (D12).
	FVector Viewer;
	const bool bPlanet = Clock.HasPlanetFrame();
	const bool bLocal = bPlanet && GetViewerLocation(Viewer);
	if (bPlanet)
	{
		ApplyPlanetSky(Clock);
		ApplyPlanetAtmosphereShadows();
		ApplySpaceExposure(Clock);
		FVector Camera;
		ApplyPlanetSkyLight(GetCameraLocation(Camera) ? &Camera : nullptr);
	}
	const float Hour = bLocal ? Clock.GetLocalHour(Viewer) : Clock.GetHour();
	const float Daylight = bLocal ? Clock.GetLocalDaylight(Viewer) : Clock.GetDaylight();
	const float Elevation = bLocal ? Clock.GetLocalSunElevation(Viewer) : UWorldClockMath::SunElevationForHour(Hour, S->SunriseHour, S->SunsetHour);
	LastDaylight = Daylight;

	// The view underground (T6b, G406): how enclosed this machine's view is, and the look at full enclosure. Nothing on a
	// planet (its fog is hidden and its exposure is the space exposure's), nothing with the drive off: enclosure 0 there.
	float Enclosure = (bDriveUnderground && !bPlanet) ? Clock.GetViewEnclosure() : 0.0f;
	float FogScaleAtFull = UndergroundFogScale;
	float MinEV100AtFull = UndergroundExposureMinEV100;
	float BiasAtFull = UndergroundExposureBias;
#if !UE_BUILD_SHIPPING
	if (bDriveUnderground && !bPlanet)
	{
		const float ForcedEnclosure = WorldClockConsole::GetUndergroundEnclosureOverride();
		Enclosure = ForcedEnclosure >= 0.0f ? FMath::Clamp(ForcedEnclosure, 0.0f, 1.0f) : Enclosure;
	}
	const float FogScaleCVar = WorldClockConsole::GetUndergroundFogScaleOverride();
	const float MinEV100CVar = WorldClockConsole::GetUndergroundMinEV100Override();
	const float BiasCVar = WorldClockConsole::GetUndergroundBiasOverride();
	FogScaleAtFull = FogScaleCVar != WorldClockConsole::UndergroundPropertyUnset ? FogScaleCVar : FogScaleAtFull;
	MinEV100AtFull = MinEV100CVar != WorldClockConsole::UndergroundPropertyUnset ? MinEV100CVar : MinEV100AtFull;
	BiasAtFull = BiasCVar != WorldClockConsole::UndergroundPropertyUnset ? BiasCVar : BiasAtFull;
#endif
	FogScaleAtFull = FMath::Clamp(FogScaleAtFull, 0.0f, 1.0f);

	if (SunLight)
	{
		SunLight->SetActorRotation(Clock.GetSunRotation());
		if (UDirectionalLightComponent* Comp = Cast<UDirectionalLightComponent>(SunLight->GetLightComponent()))
		{
			Comp->SetIntensity(AuthoredSunIntensity * SunIntensityByDaylight.GetRichCurveConst()->Eval(Daylight) * FMath::Max(Modifiers.SunIntensityScale, 0.0f));
			Comp->SetLightColor(SunColorFor(Daylight, Elevation, SunColorNight, SunColorDay, SunColorHorizon));
		}
	}
	if (SkyLight && SkyLight->GetLightComponent())
	{
		// The slot's scale, and a lightning flash as a brief brightening of the whole sky.
		SkyLight->GetLightComponent()->SetIntensity(AuthoredSkyLightIntensity * SkyLightIntensityByDaylight.GetRichCurveConst()->Eval(Daylight)
			* FMath::Max(Modifiers.SkyLightIntensityScale, 0.0f) * (1.0f + FMath::Clamp(Modifiers.LightningFlash, 0.0f, 1.0f) * LightningFlashSkyLight));
	}
	if (HeightFog && HeightFog->GetComponent() && !bPlanet)
	{
		UExponentialHeightFogComponent* Fog = HeightFog->GetComponent();
		// The enclosure's fade last: 1 at enclosure 0, so the open sky's density is exactly the curves' and the slot's.
		Fog->SetFogDensity(AuthoredFogDensity * FogDensityByDaylight.GetRichCurveConst()->Eval(Daylight) * FMath::Max(Modifiers.FogDensityScale, 0.0f)
			* ComputeEnclosedFogScale(Enclosure, FogScaleAtFull));
		Fog->SetFogInscatteringColor(FMath::Lerp(FogColorNight, FogColorDay, Daylight) * Modifiers.FogTint);
	}
	if (ExposurePostProcess)
	{
		ExposurePostProcess->bEnabled = bDriveExposure;
		ExposurePostProcess->Settings.bOverride_AutoExposureBias = true;
		ExposurePostProcess->Settings.AutoExposureBias = ComputeEnclosedExposureBias(ExposureBiasByDaylight.GetRichCurveConst()->Eval(Daylight), BiasAtFull, Enclosure);
		// Underground the auto exposure may not brighten a dark view past a minimum, so a cave without a light stays dark.
		// Only the minimum: the maximum is never overridden, so a bright view (out of a mouth) still exposes down.
		ExposurePostProcess->Settings.bOverride_AutoExposureMinBrightness = Enclosure > 0.0f;
		if (Enclosure > 0.0f)
		{
			ExposurePostProcess->Settings.AutoExposureMinBrightness = ComputeEnclosedMinEV100(OpenSkyExposureMinEV100, MinEV100AtFull, Enclosure);
		}
	}
	if (ParameterCollection)
	{
		UKismetMaterialLibrary::SetScalarParameterValue(this, ParameterCollection, TEXT("TimeOfDay"), Hour);
		UKismetMaterialLibrary::SetScalarParameterValue(this, ParameterCollection, TEXT("Daylight"), Daylight);
	}
	ApplyCloudModifiers();
}

void ADayNightController::ApplyCloudModifiers()
{
	const bool bCoverage = Modifiers.CloudCoverage >= 0.0f;
	const bool bDensity = Modifiers.CloudDensity >= 0.0f;
	if (!bCoverage && !bDensity && CloudMaterials.Num() == 0)
	{
		return; // nothing asked and nothing ever written: the authored material stays
	}
	for (UVolumetricCloudComponent* Cloud : CloudLayers)
	{
		if (!Cloud)
		{
			continue;
		}
		FDayNightCloudMaterial* Slot = CloudMaterials.FindByPredicate([Cloud](const FDayNightCloudMaterial& M) { return M.Cloud == Cloud; });
		if (!Slot)
		{
			if (!bCoverage && !bDensity)
			{
				continue;
			}
			// The first write: a dynamic instance of the layer's material, the authored values kept to restore.
			UMaterialInterface* Parent = Cloud->GetMaterial();
			if (!Parent)
			{
				continue;
			}
			UMaterialInstanceDynamic* MID = Cast<UMaterialInstanceDynamic>(Parent);
			if (!MID)
			{
				MID = UMaterialInstanceDynamic::Create(Parent, this);
				Cloud->SetMaterial(MID);
			}
			FDayNightCloudMaterial& New = CloudMaterials.AddDefaulted_GetRef();
			New.Cloud = Cloud;
			New.Material = MID;
			New.bHasCoverage = MID->GetScalarParameterValue(FMaterialParameterInfo(CloudCoverageParameter), New.AuthoredCoverage);
			New.bHasDensity = MID->GetScalarParameterValue(FMaterialParameterInfo(CloudDensityParameter), New.AuthoredDensity);
			if (!New.bHasCoverage && !New.bHasDensity)
			{
				UE_LOG(LogWorldClock, Warning, TEXT("DayNightController: the cloud material %s has neither %s nor %s; the slot cannot drive its coverage."),
					*Parent->GetName(), *CloudCoverageParameter.ToString(), *CloudDensityParameter.ToString());
			}
			Slot = &New;
		}
		if (Slot->Material && Slot->bHasCoverage)
		{
			Slot->Material->SetScalarParameterValue(CloudCoverageParameter, bCoverage ? FMath::Min(Modifiers.CloudCoverage, 1.0f) : Slot->AuthoredCoverage);
		}
		if (Slot->Material && Slot->bHasDensity)
		{
			Slot->Material->SetScalarParameterValue(CloudDensityParameter, bDensity ? FMath::Min(Modifiers.CloudDensity, 1.0f) : Slot->AuthoredDensity);
		}
	}
}
