struct VertexOut
{
    float4 position : SV_Position;
    nointerpolation uint tag : TEXCOORD0;
    float t : TEXCOORD1;
    nointerpolation float4 flatTag : TEXCOORD2;
};

VertexOut VSMain(uint vertex : SV_VertexID)
{
    // The first primitive has a one-ULP mismatch on the left edge. Its pixel
    // coverage is a rectangle. The second primitive has an oblique edge.
    // The third has aligned clip-space edges but unequal W, so completing
    // a fourth vertex from those edges would add spurious coverage.
    const float xs[9] = {-0.75, asfloat(0xbf3fffff), -0.25, 0.25, 0.375, 0.75,
                         -0.1875, -0.1875, 0.1875};
    const bool top = (vertex % 3) == 0;
    VertexOut output;
    output.position = float4(xs[vertex], top ? 0.5 : -0.5, 0.0, vertex == 8 ? 2.0 : 1.0);
    output.tag = top ? 17 : 99;
    output.t = top ? 0.0 : 1.0;
    // A complete float row has no integer neighbor from which the geometry
    // stage could infer this nointerpolation declaration.
    output.flatTag = top ? float4(0.125, 0.25, 0.5, 0.75) : float4(0.5, 0.25, 0.125, 1.0);
    return output;
}

float4 PSMain(VertexOut input, uint primitive : SV_PrimitiveID, bool front : SV_IsFrontFace) : SV_Target0
{
    const bool flatTagMatches = all(input.flatTag == float4(0.125, 0.25, 0.5, 0.75));
    return float4(front ? 1.0 : 0.25, input.tag == 17 && flatTagMatches ? 1.0 : 0.0,
        primitive == 0 ? input.t : (primitive == 1 ? 0.75 : 0.0), 1.0);
}
