// Command buddy-link (Buddy Link) is the Blinky host service: a stateless internet gateway that
// fetches the data a device subscribes to, over USB serial and TCP.
package main

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"strconv"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	_ "time/tzdata" // Windows has no zoneinfo files

	"github.com/StefanRiese/blinky-desk-companion/host/internal/autostart"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/config"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/control"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/desktop"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/discovery"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/events"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/fetch"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/firmware"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/flasher"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/hub"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/install"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/jobs"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/protocol"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/selfupdate"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/session"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/source"
	"github.com/StefanRiese/blinky-desk-companion/host/internal/tray"
	"github.com/spf13/cobra"
)

// Set by the release build (-ldflags "-X main.version=…").
var version = devVersion

// devVersion marks a build from source, which doesn't update itself from the releases.
const devVersion = "0.1.0-dev"

// self replaces the program file on "Update Buddy Link"; restartWanted makes run's caller
// start the new program once everything has stopped.
var (
	self          = &selfupdate.Updater{}
	restartWanted atomic.Bool
)

const probeURL = "https://api.open-meteo.com/"

func main() {
	// Windows release builds are GUI programs (no console window); print to the terminal
	// buddy-link was started from, if any.
	tray.AttachParentConsole()
	// buddy-link is started by double-click on Windows (tray); don't let cobra refuse that.
	cobra.MousetrapHelpText = ""

	var cfgPath, tcpAddr, serialPort, logLevel string
	var showTray, openGUI bool
	// flags applies the command-line flags, which win over the config file.
	flags := func(cfg *config.Config) {
		if tcpAddr != "" {
			cfg.TCP.Enabled, cfg.TCP.Listen = true, tcpAddr
		}
		switch serialPort {
		case "":
		case "off":
			cfg.Serial.Enabled = false
		default:
			cfg.Serial.Enabled, cfg.Serial.Port = true, serialPort
		}
		if logLevel != "" {
			cfg.Log.Level = logLevel
		}
	}
	runE := func(*cobra.Command, []string) error {
		cfg, _, err := config.Load(cfgPath)
		if err != nil {
			return err
		}
		flags(&cfg)
		byFlag := map[string]string{}
		if tcpAddr != "" {
			byFlag["tcp.enabled"], byFlag["tcp.listen"] = "--tcp", "--tcp"
		}
		if serialPort != "" {
			byFlag["serial.enabled"], byFlag["serial.port"] = "--serial", "--serial"
		}
		if logLevel != "" {
			byFlag["log.level"] = "--log-level"
		}
		level := new(slog.LevelVar)
		if err := level.UnmarshalText([]byte(cfg.Log.Level)); err != nil {
			return fmt.Errorf("log level: %w", err)
		}
		logOut := os.Stderr
		var trayOpts *tray.Options // nil: no tray
		if showTray && tray.Available {
			trayOpts = &tray.Options{ConfigDir: filepath.Dir(cfgPath)}
			if tray.Detached() {
				// Started without a terminal (Explorer, Finder, autostart): log next to the config.
				logPath := filepath.Join(trayOpts.ConfigDir, "buddy-link.log")
				if err := os.MkdirAll(trayOpts.ConfigDir, 0o700); err == nil {
					if f, err := os.Create(logPath); err == nil {
						defer f.Close()
						logOut = f
						trayOpts.LogFile = logPath
					}
				}
			}
		}
		slog.SetDefault(slog.New(slog.NewTextHandler(logOut, &slog.HandlerOptions{Level: level})))
		l := &links{path: cfgPath, flags: flags, byFlag: byFlag, level: level}
		if err := run(cfg, l, trayOpts, openGUI); err != nil || !restartWanted.Load() {
			return err
		}
		slog.Info("starting the new buddy-link")
		return self.Restart() // Unix: only returns on an error; Windows: the new one runs, this one ends
	}

	root := &cobra.Command{
		Use:           "buddy-link",
		Short:         "Buddy Link, the Blinky host service",
		Long:          "buddy-link (Buddy Link) is the Blinky host service: a stateless internet gateway that fetches\nthe data a device subscribes to, over USB serial and TCP. Without a command it runs the service.",
		Version:       version,
		Args:          cobra.NoArgs,
		RunE:          runE,
		SilenceUsage:  true,
		SilenceErrors: true,
	}
	pf := root.PersistentFlags()
	pf.StringVar(&cfgPath, "config", config.DefaultPath(), "config file (optional)")
	root.Flags().StringVar(&tcpAddr, "tcp", "", "enable the TCP transport on this address, e.g. :7531")
	root.Flags().StringVar(&serialPort, "serial", "", `serial port: "auto", a port name, or "off"`)
	root.Flags().StringVar(&logLevel, "log-level", "", "debug, info, warn, error")
	root.Flags().BoolVar(&showTray, "tray", tray.Available, "show an icon in the taskbar (Windows) or menu bar (macOS) with a Close menu")
	root.Flags().BoolVar(&openGUI, "gui", false, "open the web UI (connected devices and their settings) in the browser")

	runCmd := &cobra.Command{Use: "run", Short: "Run the service (default)", Args: cobra.NoArgs, RunE: runE}
	runCmd.Flags().AddFlagSet(root.Flags())

	configCmd := &cobra.Command{Use: "config", Short: "Host config commands"}
	configCmd.AddCommand(&cobra.Command{
		Use:   "check",
		Short: "Validate and print the merged host config (secrets masked)",
		Args:  cobra.NoArgs,
		RunE: func(*cobra.Command, []string) error {
			cfg, found, err := config.Load(cfgPath)
			if err != nil {
				return err
			}
			if found {
				fmt.Printf("# %s\n", cfgPath)
			} else {
				fmt.Printf("# %s not found, using defaults + env\n", cfgPath)
			}
			fmt.Print(cfg.Masked().YAML())
			return nil
		},
	})
	versionCmd := &cobra.Command{
		Use:   "version",
		Short: "Print the version",
		Args:  cobra.NoArgs,
		Run:   func(*cobra.Command, []string) { fmt.Println("buddy-link", version) },
	}
	var inst install.Options
	var purge, user bool
	installCmd := &cobra.Command{
		Use:   "install",
		Short: "Start buddy-link at login (--user), or install it as a system service (Linux/systemd)",
		Long: `With --user (Windows, macOS, Linux desktops) buddy-link starts when you log in: a LaunchAgent
on macOS, a systemd user unit on Linux. On Windows it opens the Startup folder for you to
put a shortcut to buddy-link.exe there (antivirus programs stop programs that add
themselves). The tray menu's "Start at login" does the same.

Without --user, install sets up a system service (Linux/systemd, e.g. a Proxmox container):
it copies this binary to /usr/local/bin/buddy-link, writes /etc/buddy-link/config.yaml
(kept if it exists), creates the buddy-link system user and a systemd service, and starts it.
Run it again to update the binary. Devices find the service via mDNS (link.tcp_host "auto").`,
		Args: cobra.NoArgs,
		RunE: func(*cobra.Command, []string) error {
			if user {
				if err := autostart.Enable(); errors.Is(err, autostart.ErrManual) {
					fmt.Println(autostart.Instructions())
					return nil
				} else if err != nil {
					return err
				}
				fmt.Println("buddy-link starts when you log in")
				return nil
			}
			inst.Out = os.Stdout
			return install.Install(inst)
		},
	}
	installCmd.Flags().BoolVar(&user, "user", false, "start at login for this user instead of a system service")
	installCmd.Flags().StringVar(&inst.TCP, "tcp", ":7531", `TCP listen address for devices on the network ("" = off)`)
	installCmd.Flags().StringVar(&inst.Serial, "serial", "auto", `serial port: "auto", a port name, or "off"`)
	installCmd.Flags().BoolVar(&inst.Start, "start", true, "enable and start the service")
	installCmd.Flags().StringVar(&inst.Root, "root", "", "write the files below this folder instead of / (for packaging; no user or service changes)")
	uninstallCmd := &cobra.Command{
		Use:   "uninstall",
		Short: "Stop and remove the system service, or the start at login (--user)",
		Args:  cobra.NoArgs,
		RunE: func(*cobra.Command, []string) error {
			if user {
				if err := autostart.Disable(); err != nil {
					return err
				}
				fmt.Println("buddy-link no longer starts at login")
				return nil
			}
			inst.Out = os.Stdout
			return install.Uninstall(inst, purge)
		},
	}
	uninstallCmd.Flags().BoolVar(&user, "user", false, "remove the start at login instead of the system service")
	uninstallCmd.Flags().BoolVar(&purge, "purge", false, "also remove /etc/buddy-link and the buddy-link user")
	uninstallCmd.Flags().StringVar(&inst.Root, "root", "", "remove the files below this folder instead of /")

	root.AddCommand(runCmd, configCmd, versionCmd, installCmd, uninstallCmd)

	if err := root.Execute(); err != nil {
		fmt.Fprintln(os.Stderr, "error:", err)
		os.Exit(1)
	}
}

func run(cfg config.Config, l *links, trayOpts *tray.Options, openGUI bool) error {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	client, err := fetch.New(fetch.Options{ProxyURL: cfg.Proxy.URL, CAFile: cfg.Proxy.CAFile, Version: version})
	if err != nil {
		return err
	}
	token, err := config.ControlToken(cfg, true)
	if err != nil {
		return err
	}
	reg := source.NewRegistry(client, cfg.Sources.Deny)
	h := hub.New(events.NewBus())
	hostname, _ := os.Hostname()
	opt := session.Options{HostName: "buddy-link@" + hostname, Version: version, Registry: reg, Hub: h}
	slog.Info("buddy-link starting", "version", version, "sources", reg.Names())

	var wg sync.WaitGroup
	errc := make(chan error, 3)
	start := func(f func() error) {
		wg.Go(func() {
			if err := f(); err != nil {
				errc <- err
			}
		})
	}

	l.ctx, l.opt = ctx, opt
	if err := l.start(cfg); err != nil {
		return err
	}
	start(func() error { l.wait(); return nil })
	jobList := &jobs.Jobs{Bus: h.Bus}
	fw := &firmware.Source{Client: client}
	srv := &control.Server{Hub: h, Token: token, Version: version, HostConfig: l, Password: cfg.GUI.Password,
		Jobs: jobList, Flasher: &flasher.Flasher{Source: fw, Jobs: jobList},
		Updater: &flasher.Updater{Hub: h, Source: fw, Jobs: jobList}, Status: func() map[string]any {
			cfg := l.Config()
			return map[string]any{
				"host":    opt.HostName,
				"serial":  map[string]any{"enabled": cfg.Serial.Enabled, "port": cfg.Serial.Port},
				"tcp":     map[string]any{"enabled": cfg.TCP.Enabled, "listen": cfg.TCP.Listen, "token": cfg.TCP.NeedsToken()},
				"sources": reg.Names(),
			}
		}}
	if trayOpts != nil {
		// A desktop session: offer "Start at login" in the web UI too, as in the tray.
		srv.Autostart = &control.Autostart{Get: autostart.Enabled, Manual: autostart.Instructions(), Set: func(on bool) error {
			if !on {
				return autostart.Disable()
			}
			if err := autostart.Enable(); !errors.Is(err, autostart.ErrManual) {
				return err
			}
			return nil // Windows: the user makes the shortcut (Manual says how)
		}}
	}
	reason := self.Check()
	if version == devVersion {
		reason = "This buddy-link was built from source: update it the same way."
	}
	go self.Cleanup() // the old program a previous update left
	srv.Self = &control.SelfUpdate{File: selfupdate.AssetName(runtime.GOOS, runtime.GOARCH), Reason: reason,
		Install: self.Install, Restart: func() {
			slog.Info("update installed, restarting")
			restartWanted.Store(true)
			stop()
		}}
	start(func() error { return srv.ListenAndServe(ctx, cfg.Control.Listen) })
	start(func() error { srv.WatchReleases(ctx); return nil }) // update offers, also for the tray
	if cfg.GUI.Listen != "" {
		start(func() error {
			// An address in use must not stop the rest: the setting is changed in the web UI.
			if err := srv.ListenAndServeLAN(ctx, cfg.GUI.Listen); err != nil {
				slog.Error("web UI for the network not started", "gui.listen", cfg.GUI.Listen, "err", err)
			}
			return nil
		})
	}
	start(func() error { watchInternet(ctx, client, h); return nil })
	uiURL := control.LoginURL(cfg.Control.Listen, token)
	if openGUI {
		go func() {
			time.Sleep(300 * time.Millisecond) // let the control API start listening
			if err := desktop.Open(uiURL); err != nil {
				slog.Warn("cannot open the browser; open the web UI yourself", "url", uiURL, "err", err)
			}
		}()
	}

	wait := func() error {
		var err error
		select {
		case <-ctx.Done():
			slog.Info("shutting down")
		case err = <-errc:
			stop()
		}
		wg.Wait()
		return err
	}
	if trayOpts == nil {
		return wait()
	}
	// The tray needs the main goroutine (macOS); the service waits in the background.
	done := make(chan error, 1)
	go func() { done <- wait() }()
	trayOpts.Version = version
	trayOpts.UIURL = uiURL
	trayOpts.FlashURL = control.LoginURLTo(cfg.Control.Listen, token, "#/flash")
	trayOpts.UpdateURL = uiURL
	trayOpts.Status = func() string { return trayStatus(h) }
	trayOpts.Updates = srv.UpdatesWaiting
	trayOpts.Autostart = &tray.Toggle{Get: srv.Autostart.Get, Set: srv.Autostart.Set}
	trayOpts.OnClose = func() {
		slog.Info("closed from the tray")
		stop()
	}
	tray.Run(ctx, *trayOpts)
	return <-done
}

// announce advertises the TCP transport with mDNS. A failure only means devices need a
// fixed link.tcp_host, so it is logged, not fatal.
func announce(ctx context.Context, cfg config.Config, name string) {
	_, portStr, err := net.SplitHostPort(cfg.TCP.Listen)
	port, _ := strconv.Atoi(portStr)
	if err != nil || port == 0 {
		slog.Warn("mdns: no fixed port to announce", "listen", cfg.TCP.Listen)
		return
	}
	txt := []string{"ver=" + version, "proto=" + strconv.Itoa(protocol.Version), "token=" + boolDigit(cfg.TCP.NeedsToken())}
	slog.Info("mdns: announcing", "service", discovery.Service, "name", name, "port", port)
	if err := discovery.Announce(ctx, name, port, txt); err != nil {
		slog.Warn("mdns: cannot announce", "err", err)
	}
}

func boolDigit(b bool) string {
	if b {
		return "1"
	}
	return "0"
}

// watchInternet checks connectivity every minute and tells devices when it changes.
func watchInternet(ctx context.Context, c *fetch.Client, h *hub.Hub) {
	for {
		online := c.Online(ctx, probeURL)
		if ctx.Err() != nil {
			return
		}
		if online != h.Net() {
			slog.Info("internet state changed", "online", online)
		}
		h.SetNet(online)
		select {
		case <-ctx.Done():
			return
		case <-time.After(time.Minute):
		}
	}
}

// trayStatus is the tray's status line: the connected devices and the internet.
func trayStatus(h *hub.Hub) string {
	n := len(h.Devices(""))
	s := fmt.Sprintf("%d Blinkies connected", n)
	switch n {
	case 0:
		s = "No Blinky connected"
	case 1:
		s = "1 Blinky connected"
	}
	if !h.Net() {
		s += " · no internet"
	}
	return s
}
