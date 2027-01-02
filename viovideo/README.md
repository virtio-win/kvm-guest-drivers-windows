# viovideo

`viovideo.sys` is a KMDF driver for the virtio-video encoder (virtio ID
30, PCI `1af4:105e`) and decoder (ID 31, PCI `1af4:105f`). It targets the
v3 extended **draft** implemented by the reference
[vhost-user-video device](https://github.com/aesteve-rh/qemu/tree/1c53602486c5ba2e7afadf07eec11e3ee0979b45/tools/vhost-user-video).
The user-mode examples encode planar YUV420 to FWHT and decode FWHT to
NV12, YUV420 or YVU420. This is a software codec test path.

## Build

Use a virtio-win build environment as described in the repository README.
From the `viovideo` directory, run `build_AllNoSdv.bat` for normal builds or
`buildAll.bat` for the additional driver checks. For a single configuration,
for example, run the following from a Windows developer command prompt.

```bat
set VIRTIO_WIN_NO_ARM=1
call build_AllNoSdv.bat Win11 x64
```

The standalone solution puts the package, `viovideo-test.exe`, `vvencode.exe` and
`vvdecode.exe` in `Install\Win11\amd64` for this configuration. Install a
signed package on the guest with `pnputil /add-driver viovideo.inf /install`.

## Interface and lifetime

Open `GUID_DEVINTERFACE_VIOVIDEO_ENCODER` to encode or
`GUID_DEVINTERFACE_VIOVIDEO` to decode. Use read and write access with
`FILE_FLAG_OVERLAPPED`. See [the shared ABI](sys/viovideo.h) for buffer
layouts and [the codec helpers](app/vviovideo/vviovideo.h) for an example
client API. Buffered IOCTLs carry control data and completions. There is one open session, one
stream and at most one pending event read per device. The session owns the
IDs returned by the driver. Reopen the device and recreate the stream after
device power loss.

Applications using the C helpers include only `vviovideo.h`. Use
`VioVideoListDevices(VV_ENCODER, &list, &count)` or
`VioVideoListDevices(VV_DECODER, &list, &count)` to take a snapshot, then
`VioVideoOpen(list, index, &device)` to open the selected interface.
Device paths stay private to the library.
Free the snapshot with `VioVideoFreeDeviceList()` after opening. A busy or
removed device fails the open. Indexes can change between snapshots.

Run `vvencode --list` or `vvdecode --list` to list indexes by role. Both examples
accept `--device N` before the file names. The default index is zero.
For device diagnostics use `viovideo-test [--encoder] [--device N] caps`.

Zero-initialize `VV_STREAM_PARAMS` and set `codec`, `pixel_format`, `width`
and `height`. Call `VioVideoCreateStream()` on the selected device. Its role
determines the stream direction. Serialize calls on each stream.

### Shared buffers

The driver allocates one page-rounded DMA buffer per resource and maps
the payload into the process that created the stream. Input is writable
and output is read-only. DMA addresses and protocol commands stay in the
driver. Queue requests carry an ID, a length and a timestamp. No frame
data is copied through an IOCTL or an intermediate library queue.

The reference QEMU device offers `GUEST_PAGES` without `NON_CONTIG`.
Its C daemon uses a single memory entry for the single-buffer layout.
Locking ordinary application pages can produce several DMA ranges, so
this driver requests one contiguous range per buffer. Large allocations
can fail under memory pressure. A backend with scatter/gather support
could use a different allocation strategy behind the same API.

Write or read the shared view directly to avoid a frame copy. A producer
that already owns a separate image may need to copy it. File I/O, the
host and the codec can still copy data. Mapping requires a signed image
with the integrity check flag for process exit notification.

1. Call `VioVideoAcquireInput()`. For encoding, fill the entire capacity,
   including any padding. Leave `stride` at zero for the natural row size
   or specify the byte stride. For decoding, leave stride at zero and
   supply at most the capacity in compressed bytes.
2. Use the original descriptor for one of two operations. To queue the
   data, call `VioVideoSubmitInput()` with the valid byte count. To
   return an unused buffer without queuing it, call `VioVideoReleaseInput()`.
   Stop using the pointer after either operation succeeds. Do not release
   a submitted buffer. After the first decoder submission, query
   `VioVideoGetOutputFormat()` for storage dimensions, stride, byte
   count and visible rectangle.
3. Call `VioVideoAcquireOutput()` for a coded packet or decoded picture.
   Return the same descriptor with `VioVideoReleaseOutput()` after
   reading it, even if the packet length is unknown. The device cannot reuse
   that plane until release. Do not modify or free a borrowed pointer.
4. After returning all views, call `VioVideoDrain()`. On success, read
   until `VV_ERROR_EOF`. The last packet can precede EOS. If the encoder
   returns `VV_ERROR_UNSUPPORTED`, all inputs completed but delayed
   output may be missing.

The library queues up to four inputs and two outputs asynchronously.
Serialize calls and release a borrowed output before acquiring input.
Only `VV_OK` lends a view. All other results are negative.

* Poll with a zero timeout. If an input slot is unavailable,
  `VioVideoAcquireInput` returns `VV_ERROR_NO_BUFFER`. A poll for output
  without a completed buffer returns `VV_ERROR_NO_DATA`.
* A positive timeout is in milliseconds. A finite wait that expires
  returns `VV_ERROR_TIMEOUT`. A negative timeout waits indefinitely.
  An input wait or drain can return `VV_ERROR_NO_BUFFER` early when
  output is ready. Consume available output and retry that operation.
  Waiting for output or the initial decoder format also checks pending
  inputs. A failed input request ends the wait. Successful completions
  do not restart the timeout.
* After a successful drain, read through `VV_ERROR_EOF`. An empty
  output poll does not indicate end of stream. A format change,
  protocol error or failed I/O on an active stream requires teardown.
  If initial format negotiation fails after the first submission, destroy
  the stream. The device may already have consumed that input.
  For `VV_ERROR_IO`, read `GetLastError()` immediately for diagnostics.

Call `VioVideoDestroyStream()` before `VioVideoClose()`. Destroying a
stream invalidates its views even on failure. If destruction fails,
close and reopen the device. After a hardware reset the old views stay
allocated until teardown and the old stream cannot be reused.

Only the stream owner can map buffers or read stream events. Creating
a stream cancels idle event reads. On owner exit the driver revokes
the mappings and schedules cleanup even if another process holds a
duplicate handle. The exclusive file stays open until its last handle
is closed.

Cancelling a request does not return its DMA buffer. The driver waits
for device completion or reset before freeing it. A reserved command
chain lets control commands proceed when the data queues are full.

## Reproduce the FWHT round trip

Use the QEMU device model and unmodified C daemon from the revision linked
above. They support the extended v3 messages and expose Linux stateful
V4L2 devices to the guest. Identify the **stateful encoder** and
**stateful decoder** nodes on the host. Substitute their paths below.
Run each daemon in its own terminal with a socket accessible to QEMU.

```sh
modprobe vicodec multiplanar=1
v4l2-ctl --list-devices
vhost-user-video --socket-path=/run/enc.sock --v4l2-device=/dev/video0
vhost-user-video --socket-path=/run/dec.sock --v4l2-device=/dev/video1
```

For a VM with 4 GiB of shared guest RAM, add the following options.
For encoding alone omit the decoder socket and device.

```sh
qemu-system-x86_64 ... -m 4G \
  -object memory-backend-memfd,id=mem,size=4G,share=on -numa node,memdev=mem \
  -chardev socket,id=enc,path=/run/enc.sock \
  -device vhost-user-video-pci,chardev=enc,dev_type=encoder \
  -chardev socket,id=dec,path=/run/dec.sock \
  -device vhost-user-video-pci,chardev=dec
```

The encoder reads complete 640x480 planar YUV420 frames (460800 bytes
each). To generate 30 test frames with FFmpeg, run the following command
in the guest or copy the resulting `input.yuv` into the guest.

```sh
ffmpeg -f lavfi -i testsrc2=size=640x480:rate=30 -frames:v 30 -pix_fmt yuv420p -f rawvideo input.yuv
```

Use new output paths. On failure the examples remove incomplete files
they created and leave existing outputs untouched. The encoder writes both
`test.fwht` and `test.fwht.sizes`. Check packet lengths and compare the
stream to a direct vicodec encode of the same input with the same settings.
Compare decoded bytes against a direct decode of the coded stream. FWHT
can be lossy.

```bat
viovideo-test.exe --encoder info
viovideo-test.exe --encoder caps
viovideo-test.exe --encoder check
vvencode.exe input.yuv test.fwht 640 480
fc /b test.fwht ref.fwht
```

For decoder-only tests use a complete FWHT elementary stream with one compressed frame size in
decimal bytes per line in `test.fwht.sizes`. The sizes must sum to the
length of `test.fwht`. A single frame can be supplied without the sidecar.
Decode the same input with Linux vicodec for the reference file.

```bat
viovideo-test.exe info
viovideo-test.exe caps
viovideo-test.exe check
vvdecode.exe test.fwht out.yuv fwht yuv420 640 480
fc /b out.yuv ref.yuv
```

Use `nv12`, `yuv420` or `yvu420` for the raw format. Generate a
separate reference for each format.

The `input_warnings` field counts decoder input completions flagged ERR
that the library has collected since the previous report. It is valid on `VV_OK` and `VV_ERROR_EOF`
and may refer to earlier inputs. The example
counts these warnings and reports them on stderr. They can occur on
every input with the reference daemon even when all output bytes match.
Encoder input errors, output errors and failed queue completions stop
the stream.

`check` exercises invalid buffers, invalid stream IDs and 1,000
cancellations on an idle device. The decoder requires one output frame
per FWHT input frame and fails on missing EOS. Compare the full output,
including any backend padding. For example, the reference backend can
return 1920x1080 frames with 1088 allocated rows.

## Limits and compatibility

* Version 0 configuration, at least six command descriptors, guest pages,
  single-buffer layout, one contiguous plane at offset zero. The device
  has a budget of 64 registered buffers and 256 MiB of resource data.
  Capability and command responses are capped at 8 KiB.
* The driver advertises the exact writable length for fixed-size replies.
  Capability queries retain room for variable-length lists.
  The driver associates queue replies with their submitted descriptors.
  It accepts OK_RESOURCE_QUEUE or OK_NODATA with the complete queue
  payload and a matching or omitted (zero) stream ID. It preserves the
  buffer flags. Events must identify the active stream. The device must
  stop producing events for a stream when it acknowledges destruction.
* The reference encoder rejects drain. Only the FWHT example accepts
  this result, after checking one packet per frame for a codec with no
  delayed output in this setup.
* The library queries the encoder for the coded buffer size. The
  reference daemon also queries COMPOSE on this queue, which vicodec
  rejects. Only for FWHT pictures aligned to 8x8 blocks and an invalid
  parameter response does the library use vicodec's allocation size
  (three bytes per pixel plus a 44-byte header). This limit applies to
  storage. The actual packet size varies with the picture.
* If the encoder omits the packet length, a successful output carries
  `VV_FRAME_FLAG_SIZE_UNKNOWN`, zero `size` and the mapped `capacity`.
  Do not write the whole plane as a packet. Only `vvencode` parses the FWHT v3 header to check
  dimensions and payload length. It rejects a conflicting nonzero size.
* The decoder reads back the selected capture format before allocating
  buffers. After an invalid-parameter response it requires the requested
  format with unchanged dimensions, crop, stride and single-plane size.
* Use aligned input dimensions for encoding, e.g. 640x480 or 1920x1088.
  The encoder rejects changes to the requested input storage layout.
  The maximum plane size is 128 MiB. Mid-stream resizing,
  codecs with delayed frames, H.264 and hardware acceleration remain
  untested on real devices. Smaller queue or device limits reduce the depth. A required minimum above the
  available depth is unsupported.
* The driver fills the event queue and reposts returned descriptors.
  The reference device can consume a descriptor on decoder drain without
  returning it. Repeated sessions can eventually exhaust the event queue.
* The interface is a device IOCTL API. Media Foundation and AVStream
  integration are outside this change.
