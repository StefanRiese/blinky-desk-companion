// Updates over the link: buddy-link sends a connected Blinky the app image of a release
// (or a file) as "ota" messages, over USB or TCP, and waits until it comes back with the
// new version.
package flasher

import (
	"context"
	"encoding/base64"
	"errors"
	"fmt"
	"log/slog"
	"time"

	"github.com/StefanRiese/blinky-desk-companion/host/internal/firmware"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/hub"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/jobs"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/protocol"
)

// UpdateRequest is what to send to which device. Without Image, the release Version
// ("" = latest) for the device's board is downloaded.
type UpdateRequest struct {
	Dev     string `json:"dev"`
	Version string `json:"version,omitempty"`
	Image   []byte `json:"-"`
}

// Updater starts update jobs.
type Updater struct {
	Hub    *hub.Hub
	Source *firmware.Source
	Jobs   *jobs.Jobs
	// BackWithin is how long to wait for the device to come back after the update.
	BackWithin time.Duration
}

// Start checks that the device is connected and runs the update as a job.
func (u *Updater) Start(req UpdateRequest) (jobs.Job, error) {
	devs := u.Hub.Devices(req.Dev)
	if len(devs) == 0 {
		return jobs.Job{}, fmt.Errorf("device %s not connected", req.Dev)
	}
	if !CanUpdate(devs[0].Info()) {
		return jobs.Job{}, errNoOTA(devs[0].Info())
	}
	board := devs[0].Info().Board
	return u.Jobs.Start("update", req.Dev, func(r jobs.Report) error {
		ctx := context.Background()
		img := req.Image
		if img == nil {
			r.Step("looking for the firmware release")
			rels, err := u.Source.Releases(ctx)
			if err != nil {
				return err
			}
			rel, asset, err := firmware.Pick(rels, req.Version, firmware.AssetName(firmware.App, board))
			if err != nil {
				return err
			}
			r.Step(fmt.Sprintf("getting %s from release %s", asset.Name, rel.Tag))
			if img, err = u.Source.Image(ctx, rel, asset); err != nil {
				return err
			}
		}
		info, err := firmware.Describe(img)
		if err != nil {
			return err
		}
		if info.Full {
			return errors.New("this is a full flash image; an update needs the app image, blinky-app-<board>.bin")
		}
		devs := u.Hub.Devices(req.Dev)
		if len(devs) == 0 {
			return fmt.Errorf("device %s went away", req.Dev)
		}
		sent, err := Send(ctx, devs[0], img, info.Version, r)
		if err != nil {
			return err
		}
		r.Step("the Blinky restarts with the new firmware")
		return u.waitBack(ctx, req.Dev, info.Version, sent)
	})
}

// blockTries is how often Send sends one block when no reply comes. The device cancels an
// update after 30 s without a block, so more tries of blockTimeout would come too late.
const (
	blockTries   = 3
	blockTimeout = 10 * time.Second
)

// refusedError is an "err" reply of the device to an "ota" message.
type refusedError struct{ msg string }

func (e refusedError) Error() string { return "the device refused the update: " + e.msg }

// Send sends img to dev as "ota" messages and returns when the device has checked it, with
// the time just before the device could restart. A block without a reply is sent again: the
// block or its ack may have been lost on the way.
func Send(ctx context.Context, dev hub.Device, img []byte, version string, r jobs.Report) (time.Time, error) {
	ask := func(msg map[string]any, timeout time.Duration) error {
		ctx, cancel := context.WithTimeout(ctx, timeout)
		defer cancel()
		reply, err := dev.Request(ctx, msg)
		if err != nil {
			return err
		}
		if reply["t"] == "err" {
			return refusedError{fmt.Sprint(reply["msg"])}
		}
		return nil
	}
	r.Step(fmt.Sprintf("sending firmware %s (%d KiB)", version, len(img)>>10))
	begin := map[string]any{"size": len(img), "sha256": firmware.SHA256(img), "version": version}
	if err := ask(map[string]any{"t": "ota", "begin": begin}, 30*time.Second); err != nil {
		return time.Time{}, err
	}
	sendBlock := func(seq int, block []byte) error {
		msg := map[string]any{"t": "ota", "seq": seq, "data": base64.StdEncoding.EncodeToString(block)}
		for try := 1; ; try++ {
			err := ask(msg, blockTimeout)
			// Only the ack was lost: firmware up to 0.3.1 has the block and refuses it the
			// second time, asking for the next one. Newer firmware acks it again.
			var refused refusedError
			if try > 1 && errors.As(err, &refused) && refused.msg == fmt.Sprintf("expected block %d", seq+1) {
				return nil
			}
			if !errors.Is(err, context.DeadlineExceeded) || ctx.Err() != nil || try == blockTries {
				return err
			}
			slog.Warn("update: no reply to a block, sending it again", "dev", dev.ID(), "block", seq, "try", try+1)
		}
	}
	for seq, off := 0, 0; off < len(img); seq, off = seq+1, off+protocol.OTABlock {
		block := img[off:min(off+protocol.OTABlock, len(img))]
		if err := sendBlock(seq, block); err != nil {
			_ = dev.Send(protocol.OTA{T: "ota", Abort: true}) // best effort; the update failed anyway
			return time.Time{}, fmt.Errorf("block %d: %w", seq, err)
		}
		r.Progress(off+len(block), len(img))
	}
	r.Step("the device checks the image")
	sent := time.Now()
	for try := 1; ; try++ {
		err := ask(map[string]any{"t": "ota", "end": true}, blockTimeout)
		var refused refusedError
		if err == nil || ctx.Err() != nil {
			return sent, err
		}
		if errors.As(err, &refused) && try == 1 {
			return sent, err
		}
		if !errors.As(err, &refused) && errors.Is(err, context.DeadlineExceeded) && try < blockTries {
			slog.Warn("update: no reply to the end, sending it again", "dev", dev.ID(), "try", try+1)
			continue
		}
		// The reply was lost, or the device restarted before it: then the update is in (and
		// firmware up to 0.4.0 refuses a second end). The next hello tells.
		r.Step("no answer from the Blinky; waiting to see whether it restarts")
		return sent, nil
	}
}

// waitBack waits until dev is connected again with firmware version (any new connection
// if version is unknown). The firmware marks itself valid before its first hello, so the
// new version in a hello means the update is kept; the old one means it was rolled back.
func (u *Updater) waitBack(ctx context.Context, dev, version string, since time.Time) error {
	within := u.BackWithin
	if within == 0 {
		within = 2 * time.Minute
	}
	deadline := time.Now().Add(within)
	for time.Now().Before(deadline) {
		for _, d := range u.Hub.Devices(dev) {
			info := d.Info()
			if info.ConnectedAt.After(since) && (version == "" || info.FW == version) {
				return nil
			}
			if info.ConnectedAt.After(since) && info.FW != version {
				return fmt.Errorf("the Blinky came back with firmware %s, not %s: the new one didn't start, so it went back", info.FW, version)
			}
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(time.Second):
		}
	}
	return fmt.Errorf("the Blinky didn't come back within %s; check it", within)
}
