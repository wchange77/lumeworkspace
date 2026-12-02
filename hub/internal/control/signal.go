// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"crypto/tls"
	"crypto/x509"
	"errors"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"os"
	"path/filepath"
	"sync"
	"time"
)

// CrossDesk proxies only the WSS route permitted by Gateway. The backend
// stays on a private network, never reachable by clients without the gateway.
func CrossDesk(backend, serverName, rootPath string) (http.Handler, error) {
	u, err := url.Parse(backend)
	if err != nil || u.Scheme != "https" || u.Hostname() == "" || u.User != nil ||
		(u.Path != "" && u.Path != "/") || u.RawQuery != "" || u.Fragment != "" {
		return nil, errors.New("control: CrossDesk backend must be an HTTPS origin")
	}
	if serverName == "" {
		serverName = u.Hostname()
	}
	return crossDeskProxy(u, serverName, rootPath)
}

func crossDeskProxy(backend *url.URL, name, rootPath string) (http.Handler, error) {
	// In Compose the backend generates its CA at first boot. Read it on first
	// use rather than accepting an unverified TLS connection while it starts.
	var mu sync.Mutex
	var proxy *httputil.ReverseProxy
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		if proxy == nil {
			cfg := &tls.Config{MinVersion: tls.VersionTLS12, ServerName: name}
			if rootPath != "" {
				root, err := crossDeskRoot(rootPath)
				cfg.RootCAs = x509.NewCertPool()
				if err != nil || !cfg.RootCAs.AppendCertsFromPEM(root) {
					mu.Unlock()
					http.Error(w, "signaling unavailable", http.StatusServiceUnavailable)
					return
				}
			}
			proxy = makeProxy(backend, cfg)
		}
		p := proxy
		mu.Unlock()
		p.ServeHTTP(w, r)
	}), nil
}

func crossDeskRoot(path string) ([]byte, error) {
	info, err := os.Stat(path)
	if err != nil {
		return nil, err
	}
	if info.IsDir() {
		files, err := filepath.Glob(filepath.Join(path, "*_root.crt"))
		if err != nil || len(files) != 1 {
			return nil, errors.New("control: expected one generated CrossDesk CA")
		}
		path = files[0]
	}
	return os.ReadFile(path)
}

func makeProxy(backend *url.URL, cfg *tls.Config) *httputil.ReverseProxy {
	t := http.DefaultTransport.(*http.Transport).Clone()
	t.Proxy = nil
	t.ForceAttemptHTTP2 = false
	t.DialContext = (&net.Dialer{Timeout: 3 * time.Second}).DialContext
	t.TLSClientConfig = cfg
	t.TLSHandshakeTimeout = 3 * time.Second
	t.ResponseHeaderTimeout = 3 * time.Second
	return &httputil.ReverseProxy{
		Transport: t,
		Rewrite: func(req *httputil.ProxyRequest) {
			req.SetURL(backend)
			req.Out.Header.Del("Cookie")
			req.Out.Header.Del("Authorization")
		},
		ErrorHandler: func(w http.ResponseWriter, _ *http.Request, _ error) {
			http.Error(w, "signaling unavailable", http.StatusBadGateway)
		},
	}
}
