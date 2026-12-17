package main

import (
	"errors"
	"strings"
	"testing"

	"github.com/AotianNeo/Anertia/internal/ioctl"
)

func TestPersistBudgetAfterLiveSuccess(t *testing.T) {
	for _, tc := range []struct {
		args string
		want uint32
	}{
		{"--max-mb 1536 --persist", 1536},
		{"--persist --max-mb=0", 0},
	} {
		p, err := parsePolicy("policy", strings.Fields(tc.args))
		if err != nil {
			t.Fatal(err)
		}
		wantReq := ioctl.PolicyRequest{VolumeID: ioctl.AllVolumesID, SetMask: ioctl.PolicySetMaxRam, MaxRamMB: tc.want}
		if p.req != wantReq || !p.persist {
			t.Fatalf("incorrect policy %+v", p)
		}
		var order string
		if err := p.apply(func(req ioctl.PolicyRequest) error { order += "live"; return nil }, func(saved ioctl.PolicyRequest) error {
			n := saved.MaxRamMB
			if n != tc.want {
				t.Fatalf("persisted %d", n)
			}
			order += "/registry"
			return nil
		}); err != nil || order != "live/registry" {
			t.Fatalf("order %s, err %v", order, err)
		}
		failure := errors.New("unavailable")
		err = p.apply(func(ioctl.PolicyRequest) error { return failure }, func(ioctl.PolicyRequest) error { t.Fatal("persisted failed policy"); return nil })
		if !errors.Is(err, failure) {
			t.Errorf("live error was lost: %v", err)
		}
		err = p.apply(func(ioctl.PolicyRequest) error { return nil }, func(ioctl.PolicyRequest) error { return failure })
		if !errors.Is(err, failure) || !strings.Contains(err.Error(), "live policy applied") {
			t.Errorf("partial success not reported: %v", err)
		}
	}
}

func TestSingleVolumePolicy(t *testing.T) {
	for _, sub := range []string{"pause", "resume", "budget", "policy"} {
		args := []string{"--drive", "d"}
		if sub == "policy" || sub == "budget" {
			args = append(args, "--max-mb=1024", "--strict-flush=1", "--defer-ms=0")
		}
		p, err := parsePolicy(sub, args)
		if err != nil || p.drive != "D:" || p.persist {
			t.Fatalf("%s options %+v err %v", sub, p, err)
		}
		if err := p.apply(nil, nil); err == nil {
			t.Error("unresolved drive could reach global policy")
		}
		p.req.VolumeID = 17
		if err := p.apply(func(req ioctl.PolicyRequest) error {
			if req.VolumeID != 17 {
				t.Error("target changed")
			}
			if sub == "pause" && req.Paused != 1 {
				t.Error("pause bit lost")
			}
			if sub == "resume" && (req.SetMask != ioctl.PolicySetPaused || req.Paused != 0) {
				t.Error("bad resume")
			}
			if (sub == "budget" || sub == "policy") && (req.MaxRamMB != 1024 || req.SetMask != ioctl.PolicySetMaxRam|ioctl.PolicySetHonorAppFlush|ioctl.PolicySetDeferMs) {
				t.Errorf("bad request %+v", req)
			}
			return nil
		}, nil); err != nil {
			t.Fatal(err)
		}
	}
	for _, raw := range []string{"--drive= --max-mb=1", "--drive=C:/ --max-mb=1", "--drive D: --max-mb 1 --persist", "--drive D: --power-mode aggressive", "--persist", "--max-mb -1", "--max-mb 262144", "--strict-flush 2", "--defer-ms 60001", "--max-mb 512 D:"} {
		if _, err := parsePolicy("policy", strings.Fields(raw)); err == nil {
			t.Errorf("accepted %q", raw)
		}
	}
}

func TestPolicyRefusesLegacyGlobalBudgetBeforeMutation(t *testing.T) {
	legacy := ioctl.GlobalStatus{ABIVersion: ioctl.ABIVersion}
	current := legacy
	current.GlobalFlags = globalSharedBudget
	for _, args := range []string{"--max-mb 1536 --persist", "--max-mb 512", "--max-mb 0"} {
		p, err := parsePolicy("policy", strings.Fields(args))
		if err != nil || p.checkDriver(legacy) == nil || p.checkDriver(current) != nil {
			t.Fatalf("capability guard failed for %s: %v", args, err)
		}
	}
	p, err := parsePolicy("policy", strings.Fields("--drive D: --max-mb 512"))
	if err != nil || p.checkDriver(legacy) != nil || p.checkDriver(ioctl.GlobalStatus{}) == nil {
		t.Fatal("single-volume compatibility mismatch")
	}
}

func TestPersistStrictFlush(t *testing.T) {
	for _, args := range []string{"--strict-flush 0 --persist", "--persist --strict-flush=1", "--strict-flush=1 --max-mb 1536 --persist"} {
		p, err := parsePolicy("policy", strings.Fields(args))
		if err != nil || !p.persist || p.req.SetMask&ioctl.PolicySetHonorAppFlush == 0 {
			t.Fatalf("%s: %v", args, err)
		}
		var calls int
		if err := p.apply(func(_ ioctl.PolicyRequest) error { return nil }, func(r ioctl.PolicyRequest) error {
			calls++
			if r != p.req {
				t.Fatal(r)
			}
			return nil
		}); err != nil || calls != 1 {
			t.Fatal(err, calls)
		}
	}
	for _, args := range []string{"--strict-flush 0 --drive D: --persist", "--max-mb 512 --defer-ms 1000 --persist"} {
		if _, err := parsePolicy("policy", strings.Fields(args)); err == nil {
			t.Fatal(args)
		}
	}
	if ioctl.ABIVersion != 2 || ioctl.IoctlSetPolicy == 0x8055A00C {
		t.Fatal("ABI 1 policy code reused")
	}
}

func TestRebindIsExplicit(t *testing.T) {
	for _, args := range []string{"", "--drive C:", "--previous-serial 1", "--drive D: --previous-serial 0", "--drive C:/ --previous-serial 1", "--drive C: --previous-serial 1 x"} {
		if _, _, _, err := parseRebind(strings.Fields(args)); err == nil {
			t.Fatal(args)
		}
	}
	d, s, layout, err := parseRebind(strings.Fields("--drive c: --previous-serial 0xFEDCBA9876543210"))
	if err != nil || layout || d != "C:" || s != 0xfedcba9876543210 {
		t.Fatal(d, s, err)
	}
}

func TestPowerModeAfterPolicy(t *testing.T) {
	bad := errors.New("not applied")
	for _, tc := range []struct {
		args, fail, want string
	}{
		{"--power-mode auto", "", "power"},
		{"--strict-flush 1 --power-mode auto", "set", "set"},
		{"--strict-flush 0 --persist --power-mode auto", "save", "set save"},
		{"--max-mb 512 --power-mode aggressive", "power", "set power"},
		{"--max-mb 512 --persist --power-mode aggressive", "", "set save power"},
	} {
		p, err := parsePolicy("policy", strings.Fields(tc.args))
		if err != nil {
			t.Fatal(err)
		}
		var calls []string
		step := func(name string) error {
			calls = append(calls, name)
			if tc.fail == name {
				return bad
			}
			return nil
		}
		err = p.commit(func(ioctl.PolicyRequest) error { return step("set") }, func(ioctl.PolicyRequest) error { return step("save") }, func(uint32) error { return step("power") })
		if strings.Join(calls, " ") != tc.want || (tc.fail == "") != (err == nil) || (tc.fail != "" && !errors.Is(err, bad)) {
			t.Fatalf("%s: got %v err=%v", tc.args, calls, err)
		}
	}
}
