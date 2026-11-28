// Instanced per-LED geometry: hand the instance-table color
// (the emitter's current color) to the fragment stage.
VARYING vec4 vLedColor;

void MAIN()
{
    vLedColor = INSTANCE_COLOR;
}
