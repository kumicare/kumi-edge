# Photo upload contract (v1)

How a camera board sends the photos of one door opening to the server. It is for the
[Phase 1A](../../docs/ROADMAP.md) experiment only. Nothing here is deployed yet.
[observation-v1](../observations/README.md) is unchanged, and photos never create or change a notification.

- [photo-upload-v1.schema.json](photo-upload-v1.schema.json): metadata of one photo.
- [examples](examples): cases for both sides. `valid.json` and `invalid.json` hold single photos, `sequences.json`
  holds uploads that depend on earlier ones, `age-headers.json` and `responses.json` cover the rest of the exchange.
- [examples/synthetic.jpg](examples/synthetic.jpg): a generated test pattern, not a photo.

## Request

One HTTPS request carries one photo.

```text
POST /photo-upload/v1/photos
Authorization: Bearer <token of this camera>
Kumi-Trigger-Age-Ms: 1840
Content-Type: multipart/form-data; boundary=...

part 1  name="metadata"  Content-Type: application/json   at most 4 KiB (4096 bytes)
part 2  name="image"     Content-Type: image/jpeg         at most 1 MiB (1048576 bytes)
```

- The camera verifies the server certificate and host name. It sends nothing if that fails. There is no plain HTTP.
- The metadata part comes first. The server can then reject a request before it reads the image.

**Token.** Each camera has its own token of at least 32 random bytes and never logs it. The server stores only a
SHA-256 hash of it and can revoke one camera without the others. It checks the token before it reads the body, and
accepts a `cameraId` only with the token of that camera.

## Identity and retries

| Field | Meaning | Same on a retry |
| --- | --- | --- |
| `captureEventId` | One door opening on this camera | Yes |
| `photoId` | One photo | Yes |
| `photoIndex` of `photoCount` | Position in the event. Later photos may be missing | Yes |
| `Kumi-Trigger-Age-Ms` header | [Age of the door event](#measuring-the-seconds) | **No** |

A retry sends the same metadata values and the same image bytes. Only the header changes. The camera drops and counts
a photo once its age is over 600000 ms (10 minutes).

| Response | Meaning | Camera |
| --- | --- | --- |
| 201 | Stored | Done |
| 200 | This photo was already stored with the same metadata and image | Done |
| 400, 413, 415 | Invalid metadata, header or image, too large, wrong type | Drop and count |
| 401, 403 | Token missing, wrong or revoked, or it belongs to another camera | Drop, count and report |
| 409 | Contradicts a stored photo, see below | Drop and count |
| 410 | The photo or its event was deleted | Drop and count |
| 408, 429, 5xx, no response | Temporary problem | Retry with backoff. Follow `Retry-After` if present |
| 3xx and every other code | Not part of this contract | Drop, count and report |

The camera never follows a redirect, also not to the same host. A redirect could send the photo and the token
somewhere else. HTTP clients often follow redirects by default, so the firmware must switch that off and test it.

The server answers 201 only after the photo and its metadata are saved. Response bodies and logs never contain
image data, tokens or metadata of other photos.

## Checks beyond the schema

Validators must apply the `format` keywords and match patterns against the whole string. UUIDs are compared by value,
so upper and lower case are equal. All times are UTC with `Z`.

The server answers **400** if one of these fails:

- `photoIndex` is not greater than `photoCount`.
- `capturedMonotonicMs` is not less than `trigger.heardMonotonicMs`.
- With a `SYNCED` clock, `capturedAt` minus `heardAt` equals the monotonic difference, within 1 ms.
- The image is a JPEG. Its length, SHA-256, width and height match `image`.
- `Kumi-Trigger-Age-Ms` is a whole number from 0 to 600000, without sign, spaces or leading zeros. It is not less than
  `capturedMonotonicMs` minus `trigger.heardMonotonicMs`.

It answers **409** and keeps what it has if the photo contradicts a stored one:

- The `photoId` is known with other metadata or another image.
- Another photo of the event already has this `photoIndex`.
- The event is known with another `cameraId`, `bootId`, `photoCount`, `trigger`, `clockQuality` or `source`.

The camera therefore decides `clockQuality` and the relation between its clocks once, when it hears the door. A clock
that is synchronized or corrected during the opening counts only from the next opening.

It answers **410** if the photo or its event was deleted. The server keeps the `photoId` and `captureEventId` of
deleted photos, and nothing else, until the experiment ends and the intake is switched off. Without this, a late
retry could bring a deleted photo back.

## Measuring the seconds

Do not subtract a camera time from a server time. The clock of a board can be
[15 seconds wrong](../observations/README.md#reset-wrap-and-late-replay), and the limit of the experiment is 6 seconds.

1. The camera first sets up the TLS connection. Then, just before it sends the request headers, it computes
   `Kumi-Trigger-Age-Ms`: its monotonic time now minus `trigger.heardMonotonicMs`. The age therefore includes the
   capture, earlier attempts and the connection setup. Every attempt computes it again.
2. The server notes its own monotonic time when the headers arrive. With the 201 it stores that arrival time and the
   age. A later 200 changes neither.
3. The door moment of a photo on the server clock is its arrival time minus its age. For an event with several photos,
   use the earliest door moment of the photos stored before the decision. It has the smallest network delay.
4. The server decides once who opened the door, and does not wait for `photoCount` photos.
   **Door to recognition = time of that decision minus the door moment.**

This works without a synchronized camera clock. It leaves out the network delay of the headers and the time between
the door opening and the first frame that the camera hears. If the server restarts between the arrival and the
decision, the time is unknown and the report says so. `heardAt` and `capturedAt` are for reading and labelling only.

## Privacy

- Metadata never holds a name, a member code, an address, a Wi-Fi name or a raw BLE frame. The model of the image
  sensor is a local diagnostic of the board and is not uploaded.
- Real photos never enter this repository, an issue, a log or CI. Tests use generated images with
  `source=SYNTHETIC_PHOTO`.
- Storage, access and deletion are the job of the server. The camera keeps photos in RAM only.
- Photos of visitors are deleted during labelling, with their face crops and features.
- After the decision of the phase, everything made from the photos is deleted too, not only the uploaded files. See
  the [decisions](../../docs/DECISIONS.md#phase-1a-decisions).
