// Copyright Daniel Raquel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

#if !UE_BUILD_SHIPPING

// The world clock's console variables read outside WorldClockConsole.cpp (they are registered there). Not in Shipping.
namespace WorldClockConsole
{
	/**
	 * wc.Underground.Enclosure: the view's enclosure forced for the sky.
	 * @return -1 (or any negative) = the clock's value; 0..1 forces it
	 */
	float GetUndergroundEnclosureOverride();

	/**
	 * wc.Underground.FogScale: ADayNightController::UndergroundFogScale overridden.
	 * @return -1000 = the property
	 */
	float GetUndergroundFogScaleOverride();

	/**
	 * wc.Underground.MinEV100: ADayNightController::UndergroundExposureMinEV100 overridden.
	 * @return -1000 = the property
	 */
	float GetUndergroundMinEV100Override();

	/**
	 * wc.Underground.Bias: ADayNightController::UndergroundExposureBias overridden.
	 * @return -1000 = the property
	 */
	float GetUndergroundBiasOverride();

	/** The value of the three property cvars that leaves the property in force. */
	constexpr float UndergroundPropertyUnset = -1000.0f;
}

#endif // !UE_BUILD_SHIPPING
