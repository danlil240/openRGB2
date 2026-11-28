// LedInstanceMaterial: fixed base tint, the LED color as emissive.
VARYING vec4 vLedColor;

void MAIN()
{
    BASE_COLOR = vec4(baseTint.rgb, opacityValue);
    ROUGHNESS = roughnessValue;
    METALNESS = metalnessValue;
    EMISSIVE_COLOR = vLedColor.rgb * emissiveScale;
}
