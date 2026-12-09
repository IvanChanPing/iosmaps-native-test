// Purpose: exact fade opacity ABI. Invocation: composite fragment shader.
// Contract: one float at offset0, fragment-only push range. Verification: shader validation.
layout(push_constant) uniform FadePush { float alpha; } push;
