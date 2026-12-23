"""K1 key pairs that sign as fc does, using only the standard library: the CI image has no Python crypto package."""

import secrets


K1_PUBLIC_PREFIX = "PUB_K1_"
K1_PRIVATE_PREFIX = "PVT_K1_"
BASE58_ALPHABET = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"
KEY_CHECKSUM_BYTES = 4
SCALAR_BYTES = 32
COMPRESSED_PUBLIC_KEY_BYTES = 33
COMPRESSED_EVEN_Y_PREFIX = 2
# fc compact signature header for a compressed public key: 27 + 4 + recovery id.
COMPACT_SIGNATURE_HEADER = 27 + 4
# Recovery id bits: the parity of the nonce point's y, and whether its x overflowed the group order.
RECOVERY_ID_Y_ODD = 1
RECOVERY_ID_X_OVERFLOW = 2
SECP256K1_P = 2**256 - 2**32 - 977
SECP256K1_N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
SECP256K1_G = (0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798,
               0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8)


def decode_key_text(text, prefix, size):
    """Return the key bytes of an fc key string, dropping its base58 checksum."""
    assert text.startswith(prefix), f"Expected a {prefix} key, got {text}"
    value = 0
    for character in text[len(prefix):]:
        value = value * len(BASE58_ALPHABET) + BASE58_ALPHABET.index(character)
    return value.to_bytes(size + KEY_CHECKSUM_BYTES, "big")[:size]


def point_add(left, right):
    """Add two affine secp256k1 points; None is the point at infinity."""
    if left is None:
        return right
    if right is None:
        return left
    if left[0] == right[0] and (left[1] + right[1]) % SECP256K1_P == 0:
        return None
    if left == right:
        slope = 3 * left[0] * left[0] * pow(2 * left[1], -1, SECP256K1_P) % SECP256K1_P
    else:
        slope = (right[1] - left[1]) * pow(right[0] - left[0], -1, SECP256K1_P) % SECP256K1_P
    x = (slope * slope - left[0] - right[0]) % SECP256K1_P
    return x, (slope * (left[0] - x) - left[1]) % SECP256K1_P


def point_multiply(scalar, point):
    """Multiply an affine secp256k1 point by a scalar, double and add."""
    result = None
    while scalar:
        if scalar & 1:
            result = point_add(result, point)
        point = point_add(point, point)
        scalar >>= 1
    return result


class K1Key:
    """K1 key pair from its fc key strings, producing signatures fc recovers."""

    def __init__(self, key_text):
        """Derive the compressed public key and check it matches the PUB_K1 string."""
        self.public_text, private_text = key_text
        self.secret = int.from_bytes(decode_key_text(private_text, K1_PRIVATE_PREFIX, SCALAR_BYTES), "big")
        x, y = point_multiply(self.secret, SECP256K1_G)
        self.public_key = bytes([COMPRESSED_EVEN_Y_PREFIX | (y & 1)]) + x.to_bytes(SCALAR_BYTES, "big")
        expected = decode_key_text(self.public_text, K1_PUBLIC_PREFIX, COMPRESSED_PUBLIC_KEY_BYTES)
        assert self.public_key == expected, f"{self.public_text} does not belong to its private key"

    def sign(self, digest):
        """Return an fc compact recoverable signature over a 32-byte digest."""
        message = int.from_bytes(digest, "big")
        while True:
            nonce = secrets.randbelow(SECP256K1_N - 1) + 1
            nonce_x, nonce_y = point_multiply(nonce, SECP256K1_G)
            r = nonce_x % SECP256K1_N
            s = pow(nonce, -1, SECP256K1_N) * (message + r * self.secret) % SECP256K1_N
            if r and s:
                recovery_id = ((RECOVERY_ID_Y_ODD if nonce_y & 1 else 0) |
                               (RECOVERY_ID_X_OVERFLOW if nonce_x >= SECP256K1_N else 0))
                return (bytes([COMPACT_SIGNATURE_HEADER + recovery_id]) +
                        r.to_bytes(SCALAR_BYTES, "big") + s.to_bytes(SCALAR_BYTES, "big"))
