package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"os"
	"os/signal"
	"syscall"

	"github.com/cubeeAi/cubee-IPC/internal/config"
	"github.com/cubeeAi/cubee-IPC/internal/device"
	"github.com/cubeeAi/cubee-IPC/internal/media"
)

func main() {
	path := flag.String("config", "configs/device.example.json", "device configuration path")
	connect := flag.Bool("connect", false, "connect configured MQTT controls and optional real camera/LiveKit")
	probe := flag.Bool("probe-mqtt", false, "verify MQTT TLS, subscriptions and getConfig, then exit without telemetry or media")
	hold := flag.Duration("probe-hold", 0, "observe the diagnostic MQTT connection after getConfig, up to 10m")
	probeMedia := flag.Bool("probe-media", false, "verify real C/Go capture and requested IDR without platform connections")
	probeBoot := flag.Bool("probe-boot", false, "read actual OS boot UUID and supported reset evidence without network or media")
	flag.Parse()
	modes := 0
	for _, selected := range []bool{*connect, *probe, *probeMedia, *probeBoot} {
		if selected {
			modes++
		}
	}
	if modes > 1 || *hold < 0 || *hold > device.MaxProbeHold || *hold != 0 && !*probe {
		fmt.Fprintln(os.Stderr, "choose --connect, --probe-mqtt, --probe-media or --probe-boot; --probe-hold requires --probe-mqtt and must be within 0..10m")
		os.Exit(2)
	}

	if *probeBoot {
		info, err := device.InspectBoot()
		if err != nil {
			fmt.Fprintln(os.Stderr, "boot diagnostic:", err)
			os.Exit(1)
		}
		if err = json.NewEncoder(os.Stdout).Encode(info); err != nil {
			os.Exit(1)
		}
		return
	}
	cfg, err := config.Load(*path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "configuration:", err)
		os.Exit(1)
	}

	if *connect || *probe || *probeMedia {
		ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
		defer stop()
		if *probeMedia {
			result, err := media.Probe(ctx, cfg.Media.Executable, cfg.Media.BoardConfig, cfg.Media.SocketPath)
			if err != nil {
				fmt.Fprintln(os.Stderr, "C/Go capture diagnostic:", err)
				os.Exit(1)
			}
			slog.Info("C/Go real capture and IDR diagnostic passed", "frames", result.Frames, "keyframes", result.Keyframes, "encoded_bytes", result.Bytes, "h264_profile", result.Profile)
			return
		}
		if *probe {
			platform, err := device.ProbeFor(ctx, cfg, *hold)
			if err != nil {
				fmt.Fprintln(os.Stderr, "MQTT diagnostic:", err)
				os.Exit(1)
			}
			slog.Info("MQTT TLS、订阅与 getConfig 诊断通过；未上报硬件状态", "device_id", cfg.DeviceID, "product_key", platform.ProductKey, "telemetry_interval_sec", platform.TelemetryIntervalSec, "connection_observed_for", *hold)
			return
		}
		if err := device.Run(ctx, cfg); err != nil && !errors.Is(err, context.Canceled) {
			fmt.Fprintln(os.Stderr, "MQTT control:", err)
			os.Exit(1)
		}
		return
	}

	slog.Info("配置已加载；未建立网络或媒体连接", "device_id", cfg.DeviceID)
}
