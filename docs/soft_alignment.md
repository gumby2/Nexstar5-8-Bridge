# Alt-Az multipoint alignment

The firmware includes a session-only multipoint alignment model for the original NexStar Alt-Az mount.

Use any supported GOTO path to select an alignment star: LX200/SkySafari, Alpaca, Stellarium, or another client. After the mount reports GOTO completion and post-GOTO RA/Dec verification succeeds, physically center the star and issue the protocol Sync operation. The bridge uses the verified GOTO target as the reference coordinates and stores a true celestial unit vector paired with the raw mount Alt/Az unit vector. Sync is disabled until this verified-GOTO state exists.

The model keeps up to eight points. Three non-degenerate points create a Taki-style frame rotation between celestial and telescope direction vectors. Additional points contribute localized, distance-weighted residual corrections rather than a single global offset. Repeating a star within 5 degrees is rejected, and the first point is rejected if its total error exceeds 30 degrees. This protects the model from an invalid mount reply or an incorrectly identified reference star.

When enabled, the correction is applied in the shared position and GOTO layers, so corrected coordinates are available to the Web UI, Alpaca, Stellarium, and LX200 consumers without changing NexStar command framing or the mount polling scheduler. Alpaca `SyncToCoordinates` and LX200 `:CM#` use the same verified-GOTO target. The dedicated Web alignment page and manual Sync buttons were removed; alignment remains a protocol-level operation. The model is intentionally not persisted across reboot yet.

The implementation follows the useful INDI alignment pattern: retain verified sync points as direction-vector pairs, solve a three-point frame transform, and use additional points for local correction. It does not alter the serialized mount scheduler or NexStar command framing.
