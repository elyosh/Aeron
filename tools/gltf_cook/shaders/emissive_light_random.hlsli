// The random numbers of the emissive light bake's shaders.

uint hash(uint x) {
	x ^= x >> 16;
	x *= 0x7feb352dU;
	x ^= x >> 15;
	x *= 0x846ca68bU;
	x ^= x >> 16;
	return x;
}

// Returns a random number in [0, 1) for sample b of pair a.
float random01(uint a, uint b) { return (float)(hash(a ^ hash(b + 0x9E3779B9u)) >> 8) * (1.0f / 16777216.0f); }
