// tailnet is a tailnet of its own for the Tailscale cases (../Readme.md): a
// control server, a DERP relay, and two peers, `allowed` and `denied`, in one
// process that talks to nothing outside the host. The policy lets `allowed`
// alone reach TCP port 22 of the node under test.
//
// The control server is Tailscale's own for its integration tests,
// tstest/integration/testcontrol, less its map stream: that one sends every
// node a filter that allows everything, and this one sends the policy.
//
// Usage:
//
//	tailnet serve DIR    run the tailnet, its files in DIR
//	tailnet pipe PORT    join standard input and output to 127.0.0.1:PORT
//	tailnet port         print a port of 127.0.0.1 that is free
//
// `pipe` is what QEMU's guestfwd runs for each connection the guest makes to
// GuestAddr, so that a guest whose network is restricted reaches the control
// server and the relay and nothing else.
//
// Files in DIR: ca.pem, the certificate the guest must trust; authkey, the
// key that lets a machine in until the first has used it; and ports, written
// last, with a line `NAME PORT` for each of
//
//	control, derp   the TLS ports behind GuestAddr
//	allowed, denied a connection goes on from that peer to port 22 of the
//	                newest node that is not a peer
//	admin           GET /nodes lists the nodes under test, oldest first,
//	                `ID ADDRESS KEY`; GET /peer gives the address of `allowed`;
//	                GET /approvals makes each login from then on wait for an
//	                approval, and GET /approve?url=URL gives it to the machine
//	                that was shown URL
package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/pem"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"

	"tailscale.com/derp/derpserver"
	"tailscale.com/tailcfg"
	"tailscale.com/tsnet"
	"tailscale.com/tstest/integration/testcontrol"
	"tailscale.com/types/key"
)

const (
	// GuestAddr is the address at which the guest finds the tailnet.
	GuestAddr = "10.0.2.100"
	authKey   = "tskey-auth-rach2-test"
	greeting  = "hello from the tailnet\n"
)

func main() {
	log.SetFlags(log.Ltime | log.Lmicroseconds)
	switch {
	case len(os.Args) == 3 && os.Args[1] == "serve":
		serve(os.Args[2])
	case len(os.Args) == 3 && os.Args[1] == "pipe":
		pipe(os.Args[2])
	case len(os.Args) == 2 && os.Args[1] == "port":
		ln, port := listen()
		ln.Close()
		fmt.Println(port)
	default:
		fmt.Fprintln(os.Stderr, "usage: tailnet serve DIR | pipe PORT | port")
		os.Exit(2)
	}
}

func check(err error) {
	if err != nil {
		log.Fatalf("tailnet: %v", err)
	}
}

// join copies between a and b until either side ends.
func join(a, b io.ReadWriteCloser) {
	done := make(chan bool, 2)
	go func() { io.Copy(a, b); done <- true }()
	go func() { io.Copy(b, a); done <- true }()
	<-done
	a.Close()
	b.Close()
}

type stdio struct{}

func (stdio) Read(p []byte) (int, error)  { return os.Stdin.Read(p) }
func (stdio) Write(p []byte) (int, error) { return os.Stdout.Write(p) }
func (stdio) Close() error                { return nil }

func pipe(port string) {
	c, err := net.Dial("tcp", "127.0.0.1:"+port)
	check(err)
	join(c, stdio{})
}

func listen() (net.Listener, int) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	check(err)
	return ln, ln.Addr().(*net.TCPAddr).Port
}

// certificate makes a certificate for GuestAddr and 127.0.0.1, valid from an
// hour ago, writes it to file, and returns it with its key.
func certificate(file string) tls.Certificate {
	k, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	check(err)
	t := &x509.Certificate{
		SerialNumber:          big.NewInt(time.Now().UnixNano()),
		Subject:               pkix.Name{CommonName: "Rach2 test tailnet"},
		NotBefore:             time.Now().Add(-time.Hour),
		NotAfter:              time.Now().Add(48 * time.Hour),
		IPAddresses:           []net.IP{net.ParseIP(GuestAddr), net.IPv4(127, 0, 0, 1)},
		KeyUsage:              x509.KeyUsageDigitalSignature | x509.KeyUsageCertSign,
		ExtKeyUsage:           []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
		BasicConstraintsValid: true,
		IsCA:                  true,
	}
	der, err := x509.CreateCertificate(rand.Reader, t, t, &k.PublicKey, k)
	check(err)
	check(os.WriteFile(file, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), 0o644))
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: k}
}

// tailnet is the state the map streams share. changed is closed and replaced
// whenever a node is updated.
type tailnet struct {
	control  *testcontrol.Server
	derpPort int

	mu      sync.Mutex
	changed chan bool
}

func (t *tailnet) wait() <-chan bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.changed
}

func (t *tailnet) announce() {
	t.mu.Lock()
	defer t.mu.Unlock()
	close(t.changed)
	t.changed = make(chan bool)
}

func isPeer(n *tailcfg.Node) bool {
	name := n.Hostinfo.Hostname()
	return name == "allowed" || name == "denied"
}

// nodes returns the nodes under test, oldest first.
func (t *tailnet) nodes() (out []*tailcfg.Node) {
	for _, n := range t.control.AllNodes() {
		if !isPeer(n) {
			out = append(out, n)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

func (t *tailnet) peer(name string) *tailcfg.Node {
	for _, n := range t.control.AllNodes() {
		if n.Hostinfo.Hostname() == name {
			return n
		}
	}
	return nil
}

// policy returns the packet filter of node n: a peer takes everything, and
// the node under test TCP port 22 from `allowed` and nothing else.
func (t *tailnet) policy(n *tailcfg.Node) []tailcfg.FilterRule {
	if isPeer(n) {
		return tailcfg.FilterAllowAll
	}
	rules := []tailcfg.FilterRule{}
	if a := t.peer("allowed"); a != nil {
		rule := tailcfg.FilterRule{
			DstPorts: []tailcfg.NetPortRange{{IP: "*", Ports: tailcfg.PortRange{First: 22, Last: 22}}},
			IPProto:  []int{6},
		}
		for _, p := range a.Addresses {
			rule.SrcIPs = append(rule.SrcIPs, p.Addr().String())
		}
		rules = append(rules, rule)
	}
	return rules
}

// derpMap is the one relay, at the address from which the node reaches it.
// Its certificate is not checked, since the relay carries only what the two
// ends encrypted.
func (t *tailnet) derpMap(n *tailcfg.Node) *tailcfg.DERPMap {
	addr := GuestAddr
	if isPeer(n) {
		addr = "127.0.0.1"
	}
	return &tailcfg.DERPMap{
		OmitDefaultRegions: true,
		Regions: map[tailcfg.DERPRegionID]*tailcfg.DERPRegion{1: {
			RegionID: 1, RegionCode: "test", RegionName: "test",
			Nodes: []*tailcfg.DERPNode{{
				Name: "1a", RegionID: 1, HostName: addr, IPv4: addr, IPv6: "none",
				STUNPort: -1, DERPPort: t.derpPort, InsecureForTests: true,
			}},
		}},
	}
}

// stream answers a map request. One that does not stream brings the node's
// endpoints and keys; one that does is sent the whole map again after every
// change, and a keep-alive each minute.
func (t *tailnet) stream(ctx context.Context, w testcontrol.MapStreamWriter, req *tailcfg.MapRequest) {
	n := t.control.Node(req.NodeKey)
	if n == nil {
		return
	}
	if !req.Stream {
		if !req.ReadOnly {
			n.Endpoints, n.DiscoKey, n.Cap = req.Endpoints, req.DiscoKey, req.Version
			if req.Hostinfo != nil {
				n.Hostinfo = req.Hostinfo.View()
				if ni := req.Hostinfo.NetInfo; ni != nil && ni.PreferredDERP != 0 {
					n.HomeDERP = ni.PreferredDERP
				}
			}
			t.control.UpdateNode(n)
			t.announce()
		}
		w.SendMapMessage(&tailcfg.MapResponse{})
		return
	}
	if !isPeer(n) {
		// The first machine is in, and its restarts bring no auth key.
		t.control.RequireAuthKey = ""
	}
	t.announce()
	for {
		changed := t.wait()
		res, err := t.control.MapResponse(req)
		if err != nil || res == nil {
			return
		}
		now := time.Now().UTC()
		res.ControlTime = &now
		res.DERPMap = t.derpMap(res.Node)
		res.PacketFilter = t.policy(res.Node)
		if w.SendMapMessage(res) != nil {
			return
		}
		select {
		case <-ctx.Done():
			return
		case <-changed:
		case <-time.After(time.Minute):
			if w.SendMapMessage(&tailcfg.MapResponse{KeepAlive: true}) != nil {
				return
			}
		}
	}
}

// forward takes connections on ln and joins each to port 22 of the newest
// node under test, dialled from the peer.
func (t *tailnet) forward(name string, peer *tsnet.Server, ln net.Listener) {
	for {
		c, err := ln.Accept()
		check(err)
		go func() {
			nodes := t.nodes()
			if len(nodes) == 0 {
				c.Close()
				return
			}
			to := netip.AddrPortFrom(nodes[len(nodes)-1].Addresses[0].Addr(), 22)
			ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
			defer cancel()
			r, err := peer.Dial(ctx, "tcp", to.String())
			if err != nil {
				log.Printf("%s: dial %v: %v", name, to, err)
				c.Close()
				return
			}
			log.Printf("%s: dial %v: connected", name, to)
			join(c, r)
		}()
	}
}

func serve(dir string) {
	cert := certificate(filepath.Join(dir, "ca.pem"))
	check(os.WriteFile(filepath.Join(dir, "authkey"), []byte(authKey+"\n"), 0o600))

	plain, plainPort := listen()
	secure, securePort := listen()
	relay, relayPort := listen()
	admin, adminPort := listen()

	t := &tailnet{derpPort: relayPort, changed: make(chan bool)}
	t.control = &testcontrol.Server{
		Logf:            func(string, ...any) {},
		RequireAuthKey:  authKey,
		ExplicitBaseURL: fmt.Sprintf("https://%s:%d", GuestAddr, securePort),
		AllOnline:       true,
	}
	t.control.AltMapStream = t.stream
	handler := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// testcontrol panics at a path it does not know.
		if p := r.URL.Path; p != "/key" && p != "/ts2021" && p != "/generate_204" && !strings.HasPrefix(p, "/machine/") {
			http.NotFound(w, r)
			return
		}
		t.control.ServeHTTP(w, r)
	})
	// HTTP/1.1 alone: both protocols take the connection over.
	server := &http.Server{Handler: handler, TLSNextProto: map[string]func(*http.Server, *tls.Conn, http.Handler){}}
	go func() { check(server.Serve(plain)) }()
	config := &tls.Config{Certificates: []tls.Certificate{cert}}
	go func() { check(server.Serve(tls.NewListener(secure, config))) }()
	derp := derpserver.New(key.NewNode(), func(string, ...any) {})
	derpHTTP := &http.Server{Handler: derpserver.Handler(derp), TLSNextProto: server.TLSNextProto}
	go func() { check(derpHTTP.Serve(tls.NewListener(relay, config))) }()

	ports := fmt.Sprintf("control %d\nderp %d\nadmin %d\n", securePort, relayPort, adminPort)
	for _, name := range []string{"allowed", "denied"} {
		peer := &tsnet.Server{
			Dir: filepath.Join(dir, name), Hostname: name, AuthKey: authKey,
			ControlURL: fmt.Sprintf("http://127.0.0.1:%d", plainPort),
			Logf:       func(string, ...any) {},
		}
		check(os.MkdirAll(peer.Dir, 0o700))
		ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
		_, err := peer.Up(ctx)
		cancel()
		check(err)
		if name == "allowed" {
			web, err := peer.Listen("tcp", ":80")
			check(err)
			go http.Serve(web, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				io.WriteString(w, greeting)
			}))
		}
		ln, port := listen()
		go t.forward(name, peer, ln)
		ports += fmt.Sprintf("%s %d\n", name, port)
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/nodes", func(w http.ResponseWriter, r *http.Request) {
		for _, n := range t.nodes() {
			fmt.Fprintf(w, "%d %v %v\n", n.ID, n.Addresses[0].Addr(), n.Key)
		}
	})
	mux.HandleFunc("/peer", func(w http.ResponseWriter, r *http.Request) {
		fmt.Fprintln(w, t.peer("allowed").Addresses[0].Addr())
	})
	mux.HandleFunc("/approvals", func(w http.ResponseWriter, r *http.Request) {
		t.control.RequireAuth = true
	})
	mux.HandleFunc("/approve", func(w http.ResponseWriter, r *http.Request) {
		if !t.control.CompleteAuth(r.FormValue("url")) {
			http.Error(w, "no machine was shown that address", http.StatusNotFound)
		}
	})
	file := filepath.Join(dir, "ports")
	check(os.WriteFile(file+".new", []byte(ports), 0o644))
	check(os.Rename(file+".new", file))
	check(http.Serve(admin, mux))
}
