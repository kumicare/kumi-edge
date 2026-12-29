# Photo upload contract (v1)

How a camera board sends the photos of one door opening to the server. It is for the
[Phase 1A](../../docs/ROADMAP.md) experiment only. Nothing here is deployed yet.
[observation-v1](../observations/README.md) is unchanged, and photos never create or change a notification.

- [photo-upload-v1.schema.json](photo-upload-v1.schema.json): metadata of one photo.
- [examples/valid.json](examples/valid.json), [examples/invalid.json](examples/invalid.json): cases for both sides.
- [examples/synthetic.jpg](examples/synthetic.jpg): a generated test pattern, not a photo.

## Request

One HTTPS request carries one photo.

```text
POST /photo-upload/v1/photos
Authorization: Bearer <token of this camera>
Kumi-Trigger-Age-Ms: 1840
Content-Type: multipart/form-data; boundary=...

part 1  name="metadata"  Content-Type: application/json   at most 4 KiB
part 2  name="image"     Content-Type: image/jpeg         at most 1 MiB (1048576 bytes)
```

- The camera verifies the server certificate and host name. It sends nothing if that fails. There is no plain HTTP.
- Each camera has its own token and never logs it. The server accepts a `cameraId` only with the token of that camera.
- The metadata part comes first. The server can then reject a request before it reads the image.

## Identity and retries

| Field | Meaning | Same on a retry |
| --- | --- | --- |
| `captureEventId` | One door opening on this camera | Yes |
| `photoId` | One photo | Yes |
| `photoIndex` of `photoCount` | Position in the event. Later photos may be missing | Yes |
| `Kumi-Trigger-Age-Ms` header | Age of the door event when this attempt starts | **No** |

UUIDs are compared by value, so upper and lower case are equal. A retry sends the same metadata values and the same image bytes. Only the header changes.

| Response | Meaning | Camera |
| --- | --- | --- |
| 201 | Stored | Done |
| 200 | This photo was already stored with the same metadata and image | Done |
| 400, 413, 415 | Invalid metadata or image, too large, wrong type | Drop the photo and count it |
| 401, 403 | Token missing or wrong, or it belongs to another camera | Drop, count and report the error |
| 409 | Known `photoId` with other metadata or another image | Drop and count. The server keeps the first one |
| 408, 429, 5xx, no response | Temporary problem | Retry with backoff. Follow `Retry-After` if present |
| 3xx and every other code | Not part of this contract | Drop, count and report the error |

The camera never follows a redirect, also not to the same host. A redirect could send the photo and the token
somewhere else. HTTP clients often follow redirects by default, so the firmware must switch that off and test it.

The server answers 201 only after the photo and its metadata are saved. Response bodies and logs never contain
image data, tokens or metadata of other photos.

## Checks beyond the schema

The schema cannot express these rules. The server answers 400 if one fails.

- `photoIndex` is not greater than `photoCount`.
- `capturedMonotonicMs` is not less than `trigger.heardMonotonicMs`.
- The image is a JPEG. Its length, SHA-256, width and height match `image`.
- `Kumi-Trigger-Age-Ms` is a whole number from 0 to 86400000.

Photos of one `captureEventId` also share `cameraId`, `bootId`, `photoCount` and `trigger`. A photo that differs
from the first stored one gets 409.

## Measuring the seconds

Do not subtract a camera time from a server time. The clock of a board can be
[15 seconds wrong](../observations/README.md#reset-wrap-and-late-replay), and the limit of the experiment is 6 seconds.

1. The camera computes `Kumi-Trigger-Age-Ms` from its monotonic clock just before it sends the request headers. It
   is the current time minus `trigger.heardMonotonicMs`. Every attempt computes it again.
2. The server notes its own monotonic time when the headers arrive, and again when recognition is finished.
3. Door to recognition = header value + the time that passed on the server.

This works without a synchronized clock. It leaves out the network delay of the headers and the time between the
door opening and the first frame that the camera hears. `heardAt` and `capturedAt` are for reading and labelling only.

## Privacy

- Metadata never holds a name, a member code, an address, a Wi-Fi name or a raw BLE frame.
- Real photos never enter this repository, an issue, a log or CI. Tests use generated images with
  `source=SYNTHETIC_PHOTO`.
- Storage, access and deletion are the job of the server. The camera keeps photos in RAM only.
- After the decision of the phase, everything made from the photos is deleted too, not only the uploaded files. See
  the [decisions](../../docs/DECISIONS.md#phase-1a-decisions).
