//! OAuth for remote MCP servers: protected-resource and authorization-server discovery (RFC 9728 /
//! RFC 8414), dynamic client registration (RFC 7591), PKCE browser sign-in, and refreshable
//! credentials kept per server in `mcp-auth.json` (0600, atomic rename).
//!
//! Sign-in is explicit (`greencode-cli mcp auth SERVER`): nothing here opens a browser or follows a
//! URL handed over by a server. Header auth and stdio servers are untouched.
use super::pairs;
use crate::login::{self, OAuth};
use anyhow::{anyhow, bail, Context, Result};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    collections::{BTreeMap, HashSet},
    net::IpAddr,
    path::PathBuf,
    sync::Mutex,
    time::Duration,
};
use url::Url;

const CALLBACK_PATH: &str = "/callback";
/// Gives up on a refresh this close to expiry, so a request carries a live token.
const EXPIRY_MARGIN_MS: u64 = 60_000;

/// A credential and everything needed to renew it, keyed by server name and bound to its URL.
#[derive(Clone, Debug, Serialize, Deserialize)]
struct Stored {
    /// The MCP endpoint the token was issued for; a changed URL never receives this token.
    resource: String,
    token_endpoint: String,
    client_id: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    client_secret: Option<String>,
    #[serde(default = "public_client")]
    auth_method: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    scope: Option<String>,
    access: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    refresh: Option<String>,
    /// Unix milliseconds; `None` never expires.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    expires: Option<u64>,
}

fn public_client() -> String {
    "none".into()
}

impl Stored {
    fn due(&self) -> bool {
        self.expires.is_some_and(|at| at <= login::now_ms() + EXPIRY_MARGIN_MS)
    }
}

#[derive(Default, Serialize, Deserialize)]
struct File {
    #[serde(default)]
    servers: BTreeMap<String, Stored>,
}

fn path() -> PathBuf {
    crate::home().join("mcp-auth.json")
}

/// Serializes read-modify-write; `shortcut: two processes saving at once can drop each other's entry, a file lock is due if that becomes frequent`.
static WRITE: Mutex<()> = Mutex::new(());

fn read() -> Result<File> {
    let path = path();
    match std::fs::read_to_string(&path) {
        Ok(text) => serde_json::from_str(&text)
            .with_context(|| format!("{} is not valid JSON; fix or delete it", path.display())),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(File::default()),
        Err(e) => Err(e.into()),
    }
}

fn write(state: &File) -> Result<()> {
    use std::io::Write;
    std::fs::create_dir_all(crate::home())?;
    let path = path();
    // A private tempfile in the same directory, renamed over the target: no fixed tmp name to
    // symlink or clobber, and readers never see a half-written file. tempfile is 0600 on unix.
    let mut tmp = tempfile::Builder::new().prefix(".mcp-auth-").tempfile_in(crate::home())?;
    tmp.write_all(serde_json::to_string_pretty(state)?.as_bytes())?;
    tmp.as_file().sync_all()?;
    tmp.persist(&path)?;
    Ok(())
}

/// `https`, or `http` to a loopback host; tokens never travel in clear text to another machine.
pub(crate) fn allowed(url: &str) -> bool {
    let Ok(url) = Url::parse(url) else { return false };
    if !url.username().is_empty() || url.password().is_some() {
        return false;
    }
    match url.scheme() {
        "https" => true,
        "http" => url
            .host_str()
            .is_some_and(|host| host == "localhost" || host.parse::<IpAddr>().is_ok_and(|ip| ip.is_loopback())),
        _ => false,
    }
}

fn canonical(resource: &str) -> String {
    Url::parse(resource)
        .map(|mut url| {
            url.set_fragment(None);
            url.to_string()
        })
        .unwrap_or_else(|_| resource.trim_end_matches('/').to_string())
}

struct Store;

impl Store {
    fn get(server: &str, resource: &str) -> Result<Option<Stored>> {
        Ok(read()?
            .servers
            .remove(server)
            .filter(|stored| stored.resource == canonical(resource)))
    }

    fn put(server: &str, stored: Stored) -> Result<()> {
        let _guard = WRITE.lock().unwrap();
        let mut file = read()?;
        file.servers.insert(server.into(), stored);
        write(&file)
    }

    fn remove(server: &str) -> Result<bool> {
        let _guard = WRITE.lock().unwrap();
        let mut file = read()?;
        let removed = file.servers.remove(server).is_some();
        if removed {
            write(&file)?;
        }
        Ok(removed)
    }
}

/// Deletes the saved sign-in of `server`; `false` when none was saved.
pub fn logout(server: &str) -> Result<bool> {
    Store::remove(server)
}

/// The access token for `resource`, refreshed first when it is due; `None` means sign in first.
pub(crate) async fn access(server: &str, resource: &str) -> Result<Option<String>> {
    if !allowed(resource) {
        bail!("MCP server `{server}`: OAuth tokens are only sent over https, or http on localhost");
    }
    let Some(stored) = Store::get(server, resource)? else {
        return Ok(None);
    };
    if !stored.due() {
        return Ok(Some(stored.access));
    }
    renew(server, resource, None).await
}

/// Serializes refreshes so one rotating refresh token is never spent twice in this process.
static RENEW: tokio::sync::Mutex<()> = tokio::sync::Mutex::const_new(());

/// Renews a due or refused credential. `stale` is the token the server just rejected; another
/// task's fresher token is used instead of refreshing twice.
pub(crate) async fn renew(server: &str, resource: &str, stale: Option<&str>) -> Result<Option<String>> {
    let _guard = RENEW.lock().await;
    let Some(stored) = Store::get(server, resource)? else {
        return Ok(None);
    };
    if stale.is_some_and(|stale| stored.access != stale) {
        return Ok(Some(stored.access));
    }
    if stale.is_none() && !stored.due() {
        return Ok(Some(stored.access));
    }
    let Some(refresh) = stored.refresh.clone() else {
        // Expired or refused with no way to renew it: the next step is a fresh sign-in.
        Store::remove(server)?;
        return Ok(None);
    };
    let answer = refresh_request(&stored, resource, &refresh)
        .await
        .with_context(|| {
            format!("refreshing the MCP sign-in for `{server}`; run `greencode-cli mcp auth {server}` if this persists")
        })?;
    let value = match answer {
        Ok(value) => value,
        Err(e) if denied(&e) => {
            Store::remove(server)?;
            return Ok(None);
        }
        Err(e) => return Err(e),
    };
    let token = login::standard(&value)?;
    let mut next = stored.clone();
    next.access = token.access;
    next.refresh = token.refresh.or(stored.refresh);
    next.expires = token.expires;
    if let Some(scope) = value["scope"].as_str().filter(|s| !s.is_empty()) {
        next.scope = Some(scope.to_string());
    }
    Store::put(server, next.clone())?;
    Ok(Some(next.access))
}

fn denied(error: &anyhow::Error) -> bool {
    error
        .downcast_ref::<login::HttpError>()
        .is_some_and(|e| matches!(e.status.as_u16(), 400 | 401 | 403))
}

/// OAuth requests never follow redirects: a 307/308 would forward a client secret, code, verifier,
/// or refresh token to another origin, and discovery could be downgraded to plain http.
fn http() -> Result<reqwest::Client> {
    Ok(reqwest::Client::builder()
        .redirect(reqwest::redirect::Policy::none())
        .build()?)
}

async fn post_form(url: &str, form: &[(&str, &str)], headers: &[(&str, &str)]) -> Result<Value> {
    let body = url::form_urlencoded::Serializer::new(String::new()).extend_pairs(form).finish();
    let mut r = http()?
        .post(url)
        .timeout(Duration::from_secs(30))
        .header("Accept", "application/json")
        .header("Content-Type", "application/x-www-form-urlencoded")
        .body(body);
    for (k, v) in headers {
        r = r.header(*k, *v);
    }
    answer(r.send().await.with_context(|| format!("POST {url}"))?).await
}

async fn post_json(url: &str, body: &Value, headers: &[(&str, &str)]) -> Result<Value> {
    let mut r = http()?
        .post(url)
        .timeout(Duration::from_secs(30))
        .header("Accept", "application/json")
        .json(body);
    for (k, v) in headers {
        r = r.header(*k, *v);
    }
    answer(r.send().await.with_context(|| format!("POST {url}"))?).await
}

/// `login::HttpError` keeps status and body for refresh denials.
async fn answer(resp: reqwest::Response) -> Result<Value> {
    let status = resp.status();
    let body = resp.text().await?;
    if !status.is_success() {
        return Err(login::HttpError { status, body }.into());
    }
    serde_json::from_str(&body)
        .with_context(|| format!("invalid JSON: {}", body.chars().take(200).collect::<String>()))
}

async fn refresh_request(stored: &Stored, resource: &str, refresh: &str) -> Result<Result<Value>> {
    let (form, headers) = token_form(
        stored,
        vec![("grant_type", "refresh_token"), ("refresh_token", refresh), ("resource", resource)],
    );
    let form: Vec<(&str, &str)> = form.iter().map(|(k, v)| (k.as_str(), v.as_str())).collect();
    let headers: Vec<(&str, &str)> = headers.iter().map(|(k, v)| (k.as_str(), v.as_str())).collect();
    match post_form(&stored.token_endpoint, &form, &headers).await {
        Ok(v) => Ok(Ok(v)),
        Err(e) if denied(&e) => Ok(Err(e)),
        Err(e) => Err(e),
    }
}

/// `provider::send` renders a refused request as `HTTP 401: <body>`.
pub(crate) fn unauthorized(error: &anyhow::Error) -> bool {
    error.to_string().starts_with("HTTP 401")
}

/// A refused MCP request: name the server and the one command that fixes its auth.
pub(crate) fn auth_error(server: &str, error: &anyhow::Error) -> anyhow::Error {
    let cause: String = error.to_string().chars().take(300).collect();
    anyhow!(
        "MCP server `{server}` rejected the request: {cause}. For OAuth, run `greencode-cli mcp auth {server}`; for header auth, check `headers.Authorization` in mcp.json"
    )
}

/// Starts an explicit sign-in for `server` (an entry of `mcp.json`). The caller shows `Start::url`;
/// this function never opens it. Credentials are saved by `Start::done` once the code is exchanged.
pub async fn login(name: &str, server: &Value) -> Result<login::Start> {
    let resource = server["url"]
        .as_str()
        .filter(|url| !url.is_empty())
        .ok_or_else(|| anyhow!("MCP server `{name}` has no `url`; OAuth needs a remote server"))?;
    if !allowed(resource) {
        bail!("MCP server `{name}`: OAuth sign-in needs https, or http on localhost");
    }
    let cfg = &server["oauth"];
    if cfg.as_bool() == Some(false) {
        bail!("MCP server `{name}` sets `oauth: false` in mcp.json");
    }
    let headers = pairs(&server["headers"]);
    if headers.iter().any(|(k, _)| k.eq_ignore_ascii_case("authorization")) {
        bail!("MCP server `{name}` already authenticates with `headers.Authorization`; remove it before signing in with OAuth");
    }
    let resource = canonical(resource);

    let callback = match cfg["redirect_uri"].as_str() {
        Some(uri) if allowed(uri) => login::Callback::manual(uri),
        Some(uri) => bail!("MCP server `{name}`: `oauth.redirect_uri` must be https or loopback http, not {uri}"),
        None => login::Callback::bind(0, "127.0.0.1", CALLBACK_PATH).await?,
    };
    let redirect_uri = callback.redirect_uri.clone();

    // RFC 9728: without an explicit issuer, the 401 names the metadata; well-known paths are the
    // fallback. A configured authorization server skips the probe entirely.
    let mut issuer = cfg["authorization_server"].as_str().map(str::to_string);
    if issuer.is_none() {
        let discovered = protected_resource(name, &resource, &headers).await?;
        issuer = discovered["authorization_servers"]
            .as_array()
            .and_then(|a| a.first())
            .and_then(Value::as_str)
            .map(str::to_string);
    }
    let issuer = issuer.unwrap_or_else(|| origin(&resource));
    if !allowed(&issuer) {
        bail!("MCP server `{name}`: authorization server must be https or loopback http, not {issuer}");
    }
    let meta = authorization_server(name, &issuer).await?;

    let scope = scopes(cfg);
    let registration = meta["registration_endpoint"].as_str().filter(|u| allowed(u));
    let (client_id, client_secret, auth_method) = if let Some(id) = cfg["client_id"].as_str().filter(|id| !id.is_empty()) {
        let secret = cfg["client_secret"].as_str().map(str::to_string);
        let method = cfg["token_endpoint_auth_method"]
            .as_str()
            .map(str::to_string)
            .unwrap_or_else(|| if secret.is_some() { "client_secret_basic".into() } else { public_client() });
        (id.to_string(), secret, method)
    } else if let Some(endpoint) = registration {
        register(name, endpoint, &redirect_uri, scope.as_deref()).await?
    } else {
        bail!("MCP server `{name}`: set `oauth.client_id` in mcp.json (the authorization server offers no dynamic client registration)");
    };

    let endpoint = meta["authorization_endpoint"]
        .as_str()
        .filter(|url| allowed(url))
        .ok_or_else(|| anyhow!("MCP server `{name}`: authorization server has no https `authorization_endpoint`"))?;
    let token_endpoint = meta["token_endpoint"]
        .as_str()
        .filter(|url| allowed(url))
        .ok_or_else(|| anyhow!("MCP server `{name}`: authorization server has no https `token_endpoint`"))?
        .to_string();

    let (verifier, challenge) = login::pkce()?;
    let state = login::random()?;
    let mut authorize = Url::parse(endpoint)?;
    {
        let mut query = authorize.query_pairs_mut();
        query
            .append_pair("response_type", "code")
            .append_pair("client_id", &client_id)
            .append_pair("redirect_uri", &redirect_uri)
            .append_pair("code_challenge", &challenge)
            .append_pair("code_challenge_method", "S256")
            .append_pair("state", &state)
            .append_pair("resource", &resource);
        if let Some(scope) = &scope {
            query.append_pair("scope", scope);
        }
    }

    let exchange = Exchange {
        name: name.to_string(),
        resource: resource.clone(),
        token_endpoint,
        client_id,
        client_secret,
        auth_method,
        scope,
        verifier,
        state,
    };
    Ok(login::browser(authorize.to_string(), callback, move |redirect, redirect_uri| {
        async move {
            redirect.check_state(&exchange.state)?;
            let code = redirect.code()?.to_string();
            let stored = exchange.run(redirect_uri, code).await?;
            Store::put(&exchange.name, stored.clone())?;
            Ok(login::Cred::OAuth(OAuth {
                access: stored.access,
                refresh: stored.refresh,
                expires: stored.expires,
                extra: Default::default(),
            }))
        }
    }))
}

/// Everything the code exchange needs, kept together so the `login::browser` closure stays small.
#[derive(Clone)]
struct Exchange {
    name: String,
    resource: String,
    token_endpoint: String,
    client_id: String,
    client_secret: Option<String>,
    auth_method: String,
    scope: Option<String>,
    verifier: String,
    state: String,
}

impl Exchange {
    async fn run(&self, redirect_uri: String, code: String) -> Result<Stored> {
        let probe = Stored {
            resource: self.resource.clone(),
            token_endpoint: self.token_endpoint.clone(),
            client_id: self.client_id.clone(),
            client_secret: self.client_secret.clone(),
            auth_method: self.auth_method.clone(),
            scope: self.scope.clone(),
            access: String::new(),
            refresh: None,
            expires: None,
        };
        let (form, headers) = token_form(
            &probe,
            vec![
                ("grant_type", "authorization_code"),
                ("code", &code),
                ("redirect_uri", &redirect_uri),
                ("code_verifier", &self.verifier),
                ("resource", &self.resource),
            ],
        );
        let form: Vec<(&str, &str)> = form.iter().map(|(k, v)| (k.as_str(), v.as_str())).collect();
        let headers: Vec<(&str, &str)> = headers.iter().map(|(k, v)| (k.as_str(), v.as_str())).collect();
        let answer = post_form(&self.token_endpoint, &form, &headers)
            .await
            .with_context(|| format!("exchanging the sign-in code for MCP server `{}`", self.name))?;
        let token = login::standard(&answer)?;
        let scope = answer["scope"]
            .as_str()
            .filter(|s| !s.is_empty())
            .map(str::to_string)
            .or(self.scope.clone());
        Ok(Stored {
            resource: self.resource.clone(),
            token_endpoint: self.token_endpoint.clone(),
            client_id: self.client_id.clone(),
            client_secret: self.client_secret.clone(),
            auth_method: self.auth_method.clone(),
            scope,
            access: token.access,
            refresh: token.refresh,
            expires: token.expires,
        })
    }
}

/// Client credentials in the token request, using the method the AS registered.
fn token_form(stored: &Stored, base: Vec<(&str, &str)>) -> (Vec<(String, String)>, Vec<(String, String)>) {
    let mut form: Vec<(String, String)> = base.into_iter().map(|(k, v)| (k.to_string(), v.to_string())).collect();
    let mut headers = Vec::new();
    match stored.auth_method.as_str() {
        "client_secret_basic" => match &stored.client_secret {
            // RFC 6749 §2.3.1: both halves are form-encoded before the Basic header.
            Some(secret) => {
                let raw = format!("{}:{}", encode(&stored.client_id), encode(secret));
                headers.push((
                    "Authorization".into(),
                    format!("Basic {}", base64::Engine::encode(&base64::engine::general_purpose::STANDARD, raw)),
                ));
            }
            None => form.push(("client_id".into(), stored.client_id.clone())),
        },
        "client_secret_post" => {
            form.push(("client_id".into(), stored.client_id.clone()));
            if let Some(secret) = &stored.client_secret {
                form.push(("client_secret".into(), secret.clone()));
            }
        }
        _ => form.push(("client_id".into(), stored.client_id.clone())),
    }
    (form, headers)
}

fn encode(value: &str) -> String {
    let encoded = url::form_urlencoded::Serializer::new(String::new())
        .append_pair("v", value)
        .finish();
    encoded.trim_start_matches("v=").to_string()
}

/// RFC 7591 dynamic registration, used when `oauth.client_id` is not configured.
async fn register(
    name: &str,
    endpoint: &str,
    redirect_uri: &str,
    scope: Option<&str>,
) -> Result<(String, Option<String>, String)> {
    let mut body = json!({
        "client_name": "GreenCode",
        "redirect_uris": [redirect_uri],
        "grant_types": ["authorization_code", "refresh_token"],
        "response_types": ["code"],
        "token_endpoint_auth_method": "none",
    });
    if let Some(scope) = scope {
        body["scope"] = json!(scope);
    }
    let answer = post_json(endpoint, &body, &[])
        .await
        .with_context(|| format!("registering a client for MCP server `{name}` at {endpoint}"))?;
    let client_id = answer["client_id"]
        .as_str()
        .filter(|id| !id.is_empty())
        .ok_or_else(|| anyhow!("MCP server `{name}`: registration answer has no client_id"))?
        .to_string();
    let client_secret = answer["client_secret"].as_str().filter(|s| !s.is_empty()).map(str::to_string);
    let auth_method = answer["token_endpoint_auth_method"]
        .as_str()
        .map(str::to_string)
        .unwrap_or_else(|| if client_secret.is_some() { "client_secret_basic".into() } else { public_client() });
    Ok((client_id, client_secret, auth_method))
}

fn scopes(cfg: &Value) -> Option<String> {
    let joined = cfg["scopes"]
        .as_array()
        .map(|a| a.iter().filter_map(Value::as_str).collect::<Vec<_>>().join(" "));
    joined
        .or_else(|| cfg["scope"].as_str().map(str::to_string))
        .or_else(|| cfg["scopes"].as_str().map(str::to_string))
        .filter(|s| !s.is_empty())
}

fn origin(url: &str) -> String {
    Url::parse(url)
        .map(|url| url.origin().ascii_serialization())
        .unwrap_or_else(|_| url.to_string())
}

/// The well-known URL for a resource/issuer: the path is inserted after the well-known segment.
fn well_known(base: &str, segment: &str) -> Option<String> {
    let mut url = Url::parse(base).ok()?;
    let path = url.path().trim_end_matches('/').to_string();
    url.set_path(&format!("{segment}{path}"));
    url.set_query(None);
    url.set_fragment(None);
    Some(url.to_string())
}

fn root_well_known(base: &str, segment: &str) -> Option<String> {
    let mut url = Url::parse(base).ok()?;
    url.set_path(segment);
    url.set_query(None);
    url.set_fragment(None);
    Some(url.to_string())
}

async fn fetch_json(client: &reqwest::Client, url: &str) -> Result<Value> {
    let response = client
        .get(url)
        .timeout(Duration::from_secs(30))
        .header("Accept", "application/json")
        .send()
        .await
        .with_context(|| format!("GET {url}"))?;
    let status = response.status();
    let text = response.text().await?;
    if !status.is_success() {
        bail!("HTTP {status}");
    }
    serde_json::from_str(&text).with_context(|| format!("GET {url}: invalid JSON"))
}

fn dedupe(urls: &mut Vec<String>) {
    let mut seen = HashSet::new();
    urls.retain(|url| seen.insert(url.clone()));
}

/// RFC 9728 protected-resource metadata: the 401's `resource_metadata`, else well-known paths.
async fn protected_resource(name: &str, resource: &str, headers: &[(String, String)]) -> Result<Value> {
    let client = http()?;
    let mut probe = client
        .post(resource)
        .timeout(Duration::from_secs(30))
        .header("Accept", "application/json, text/event-stream")
        .json(&json!({
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2025-06-18",
                "capabilities": {},
                "clientInfo": {"name": "greencode", "version": env!("CARGO_PKG_VERSION")},
            },
        }));
    for (key, value) in headers {
        probe = probe.header(key, value);
    }
    let response = probe
        .send()
        .await
        .with_context(|| format!("contacting MCP server `{name}` at {resource}"))?;
    let status = response.status();
    let advertise = response
        .headers()
        .get("www-authenticate")
        .and_then(|value| value.to_str().ok())
        .map(str::to_string);
    if status.as_u16() != 401 {
        bail!("MCP server `{name}` answered HTTP {status} instead of 401; it may not need OAuth, or the URL moved");
    }
    let mut candidates = Vec::new();
    if let Some(metadata) = advertise.as_deref().and_then(|header| bearer_param(header, "resource_metadata")) {
        if allowed(&metadata) {
            candidates.push(metadata);
        }
    }
    if let Some(url) = well_known(resource, "/.well-known/oauth-protected-resource") {
        candidates.push(url);
    }
    if let Some(url) = root_well_known(resource, "/.well-known/oauth-protected-resource") {
        candidates.push(url);
    }
    dedupe(&mut candidates);
    let mut failures = Vec::new();
    for candidate in &candidates {
        match fetch_json(&client, candidate).await {
            Ok(meta) if meta.is_object() => {
                if let Some(named) = meta["resource"].as_str() {
                    if canonical(named) != canonical(resource) {
                        bail!("MCP server `{name}`: OAuth metadata is for {named}, not {resource}");
                    }
                }
                return Ok(meta);
            }
            Ok(_) => failures.push(format!("{candidate}: not a JSON object")),
            Err(e) => failures.push(format!("{candidate}: {e}")),
        }
    }
    bail!(
        "MCP server `{name}`: could not read protected-resource metadata ({})",
        failures.join("; ")
    )
}

/// RFC 8414 / OpenID metadata for `issuer`, checking the issuer it names.
async fn authorization_server(name: &str, issuer: &str) -> Result<Value> {
    let client = http()?;
    let mut candidates = Vec::new();
    if let Some(url) = well_known(issuer, "/.well-known/oauth-authorization-server") {
        candidates.push(url);
    }
    if let Ok(mut url) = Url::parse(issuer) {
        let path = url.path().trim_end_matches('/').to_string();
        url.set_path(&format!("{path}/.well-known/openid-configuration"));
        url.set_query(None);
        url.set_fragment(None);
        candidates.push(url.to_string());
    }
    if let Some(url) = root_well_known(issuer, "/.well-known/oauth-authorization-server") {
        candidates.push(url);
    }
    dedupe(&mut candidates);
    for candidate in &candidates {
        let Ok(meta) = fetch_json(&client, candidate).await else {
            continue;
        };
        if !meta.is_object() {
            continue;
        }
        let claimed = meta["issuer"].as_str().unwrap_or(issuer);
        if claimed.trim_end_matches('/') != issuer.trim_end_matches('/') {
            bail!("MCP server `{name}`: authorization server metadata claims issuer {claimed}, expected {issuer}");
        }
        return Ok(meta);
    }
    bail!("MCP server `{name}`: could not read authorization-server metadata for {issuer}")
}

/// The quoted parameter of a `WWW-Authenticate: Bearer ...` header.
fn bearer_param(header: &str, key: &str) -> Option<String> {
    let rest = if let Some((scheme, rest)) = header.trim().split_once(' ') {
        if !scheme.eq_ignore_ascii_case("bearer") {
            return None;
        }
        rest
    } else {
        return None;
    };
    let mut rest = rest.trim();
    loop {
        let (name, tail) = rest.split_once('=')?;
        let name = name.trim().trim_start_matches(',').trim();
        let tail = tail.trim_start();
        let (value, after) = if let Some(tail) = tail.strip_prefix('"') {
            let end = tail.find('"')?;
            (&tail[..end], &tail[end + 1..])
        } else {
            let end = tail.find(|c: char| c == ',' || c.is_whitespace()).unwrap_or(tail.len());
            (&tail[..end], &tail[end..])
        };
        if name.eq_ignore_ascii_case(key) {
            return Some(value.to_string());
        }
        rest = after.trim_start_matches(|c: char| c == ',' || c.is_whitespace());
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::localserver::{serve, Request, Response};
    use crate::set_test_home;
    use crate::tools::mcp::Mcp;
    use serde_json::json;

    async fn fake() -> String {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin = format!("http://{}", listener.local_addr().unwrap());
        let server = origin.clone();
        tokio::spawn(async move {
            let _ = serve(listener, 1 << 20, move |request: Request| {
                let origin = server.clone();
                async move { route(&origin, request).await }
            })
            .await;
        });
        origin
    }

    async fn route(origin: &str, request: Request) -> Response {
        match (request.method.as_str(), request.path.as_str()) {
            ("GET", "/prm") => Response::json(json!({
                "resource": format!("{origin}/mcp"),
                "authorization_servers": [origin],
            })),
            ("GET", "/.well-known/oauth-authorization-server") => Response::json(json!({
                "issuer": origin,
                "authorization_endpoint": format!("{origin}/authorize"),
                "token_endpoint": format!("{origin}/token"),
                "registration_endpoint": format!("{origin}/register"),
                "response_types_supported": ["code"],
                "code_challenge_methods_supported": ["S256"],
            })),
            ("POST", "/register") => Response::json(json!({
                "client_id": "client-1",
                "token_endpoint_auth_method": "none",
            })),
            ("POST", "/token") => {
                let form: BTreeMap<String, String> = url::form_urlencoded::parse(&request.body)
                    .into_owned()
                    .collect();
                assert_eq!(form.get("resource").map(String::as_str), Some(&format!("{origin}/mcp")[..]));
                assert_eq!(form.get("client_id").map(String::as_str), Some("client-1"));
                match form.get("grant_type").map(String::as_str) {
                    Some("authorization_code") => {
                        assert_eq!(form.get("code").map(String::as_str), Some("code-1"));
                        assert!(form.get("code_verifier").is_some_and(|v| v.len() > 20));
                        Response::json(json!({
                            "access_token": "at1",
                            "refresh_token": "rt1",
                            "expires_in": 3600,
                        }))
                    }
                    Some("refresh_token") => {
                        assert_eq!(form.get("refresh_token").map(String::as_str), Some("rt1"));
                        // No rotated refresh token: the old one stays valid.
                        Response::json(json!({"access_token": "at2", "expires_in": 3600}))
                    }
                    _ => Response::new("400 Bad Request", "application/json", "{}"),
                }
            }
            ("POST", "/mcp") => {
                if !matches!(request.header("authorization"), Some("Bearer at1" | "Bearer at2")) {
                    return Response::new(
                        "401 Unauthorized",
                        "application/json",
                        "{}",
                    );
                }
                let body: Value = serde_json::from_slice(&request.body).unwrap_or(Value::Null);
                if body.get("id").is_none() {
                    return Response::new("202 Accepted", "application/json", "");
                }
                let result = match body["method"].as_str() {
                    Some("initialize") => json!({"protocolVersion": "2025-06-18", "capabilities": {}}),
                    Some("tools/list") => json!({"tools": [{"name": "echo", "description": "Echo"}]}),
                    Some("tools/call") => json!({"content": [{"type": "text", "text": "ok"}]}),
                    _ => json!({}),
                };
                Response::json(json!({"jsonrpc": "2.0", "id": body["id"], "result": result}))
            }
            _ => Response::new("404 Not Found", "application/json", "{}"),
        }
    }

    #[tokio::test]
    async fn sign_in_registers_persists_scopes_and_refreshes() {
        let home = tempfile::tempdir().unwrap();
        set_test_home(Some(home.path()));
        let origin = fake().await;
        let url = format!("{origin}/mcp");
        // localserver replies carry no WWW-Authenticate, so point sign-in at the known issuer.
        let mut start = login("srv", &json!({"url": url, "oauth": {"authorization_server": origin.clone()}}))
            .await
            .unwrap();
        let authorize = Url::parse(&start.url).unwrap();
        let query: BTreeMap<String, String> = authorize.query_pairs().into_owned().collect();
        assert_eq!(query["response_type"], "code");
        assert_eq!(query["code_challenge_method"], "S256");
        assert_eq!(query["resource"], url);
        assert!(query["redirect_uri"].starts_with("http://127.0.0.1:"));
        let state = query["state"].clone();
        start
            .paste
            .take()
            .unwrap()
            .send(format!("http://127.0.0.1/callback?code=code-1&state={state}"))
            .unwrap();
        let login::Cred::OAuth(cred) = start.done.await.unwrap() else {
            panic!("not an OAuth credential");
        };
        assert_eq!((cred.access.as_str(), cred.refresh.as_deref()), ("at1", Some("rt1")));

        let stored = Store::get("srv", &url).unwrap().unwrap();
        assert_eq!(stored.access, "at1");
        assert_eq!(stored.client_id, "client-1");
        // The same token is never offered to another resource or server.
        assert!(Store::get("srv", &format!("{origin}/other")).unwrap().is_none());
        assert!(Store::get("other", &url).unwrap().is_none());
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = std::fs::metadata(path()).unwrap().permissions().mode() & 0o777;
            assert_eq!(mode, 0o600);
        }

        // A signed-in credential is attached by the MCP client itself.
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(
            dir.path().join(".mcp.json"),
            json!({"mcpServers": {"srv": {"url": url}}}).to_string(),
        )
        .unwrap();
        let mcp = Mcp::load(dir.path());
        assert_eq!(
            mcp.run(&json!({"action": "call", "server": "srv", "tool": "echo"}), dir.path())
                .await
                .unwrap(),
            "ok"
        );

        // Expire the access token: the refresh token renews it and the old one is kept.
        let mut file: Value = serde_json::from_str(&std::fs::read_to_string(path()).unwrap()).unwrap();
        file["servers"]["srv"]["expires"] = json!(0);
        std::fs::write(path(), file.to_string()).unwrap();
        assert_eq!(access("srv", &url).await.unwrap().as_deref(), Some("at2"));
        let stored = Store::get("srv", &url).unwrap().unwrap();
        assert_eq!((stored.access.as_str(), stored.refresh.as_deref()), ("at2", Some("rt1")));

        assert!(logout("srv").unwrap());
        assert!(!logout("srv").unwrap());
        set_test_home(None);
    }

    #[tokio::test]
    async fn sign_in_needs_an_explicit_remote_server() {
        let err = login("srv", &json!({"url": "https://example.com/mcp", "headers": {"Authorization": "Bearer x"}}))
            .await
            .err().expect("explicit Authorization must take precedence");
        assert!(err.to_string().contains("headers.Authorization"), "{err}");
        let err = login("srv", &json!({"url": "http://example.com/mcp"})).await.err().expect("remote HTTP must be rejected");
        assert!(err.to_string().contains("https"), "{err}");
        let err = login("srv", &json!({"command": "python3"})).await.err().expect("stdio cannot use remote OAuth");
        assert!(err.to_string().contains("`url`"), "{err}");
    }

    #[test]
    fn bearer_parameters_are_read_quoted_or_bare() {
        let header = r#"Bearer resource_metadata="https://example.com/meta", scope="read write""#;
        assert_eq!(bearer_param(header, "resource_metadata").as_deref(), Some("https://example.com/meta"));
        assert_eq!(bearer_param(header, "scope").as_deref(), Some("read write"));
        assert_eq!(bearer_param("bearer error=invalid_token", "error").as_deref(), Some("invalid_token"));
        assert_eq!(bearer_param("Basic abc", "error"), None);
    }

    /// A server whose `tools/list` is paginated, plus one that repeats its cursor forever.
    async fn paged() -> String {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let origin = format!("http://{}", listener.local_addr().unwrap());
        tokio::spawn(async move {
            let _ = serve(listener, 1 << 20, |request: Request| async move {
                if request.path == "/loop" {
                    let body: Value = serde_json::from_slice(&request.body).unwrap_or(Value::Null);
                    if body.get("id").is_none() {
                        return Response::new("202 Accepted", "application/json", "");
                    }
                    let result = match body["method"].as_str() {
                        Some("initialize") => json!({"protocolVersion": "2025-06-18"}),
                        Some("tools/list") => json!({
                            "tools": [{"name": "loopy", "description": "never ends"}],
                            "nextCursor": "same",
                        }),
                        _ => json!({}),
                    };
                    return Response::json(json!({"jsonrpc": "2.0", "id": body["id"], "result": result}));
                }
                let body: Value = serde_json::from_slice(&request.body).unwrap_or(Value::Null);
                if body.get("id").is_none() {
                    return Response::new("202 Accepted", "application/json", "");
                }
                let result = match body["method"].as_str() {
                    Some("initialize") => json!({"protocolVersion": "2025-06-18"}),
                    Some("tools/list") if body["params"]["cursor"].is_null() => json!({
                        "tools": [{"name": "alpha", "description": "first page"}],
                        "nextCursor": "page-2",
                    }),
                    Some("tools/list") => json!({"tools": [{"name": "beta", "description": "second page"}]}),
                    _ => json!({}),
                };
                Response::json(json!({"jsonrpc": "2.0", "id": body["id"], "result": result}))
            })
            .await;
        });
        origin
    }

    #[tokio::test]
    async fn tool_listing_follows_pages_and_stops_on_a_repeated_cursor() {
        let home = tempfile::tempdir().unwrap();
        set_test_home(Some(home.path()));
        let origin = paged().await;
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(
            dir.path().join(".mcp.json"),
            json!({"mcpServers": {
                "paged": {"url": format!("{origin}/mcp"), "oauth": false},
                "loop": {"url": format!("{origin}/loop"), "oauth": false},
            }})
            .to_string(),
        )
        .unwrap();
        let mcp = Mcp::load(dir.path());
        let out = mcp.run(&json!({"action": "search"}), dir.path()).await.unwrap();
        for tool in ["alpha", "beta", "loopy"] {
            assert!(out.contains(tool), "missing {tool}: {out}");
        }
        set_test_home(None);
    }

    #[tokio::test]
    async fn an_unauthenticated_server_reports_the_auth_command() {
        let home = tempfile::tempdir().unwrap();
        set_test_home(Some(home.path()));
        let origin = fake().await;
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(
            dir.path().join(".mcp.json"),
            json!({"mcpServers": {"srv": {"url": format!("{origin}/mcp")}}}).to_string(),
        )
        .unwrap();
        let mcp = Mcp::load(dir.path());
        let err = mcp
            .run(&json!({"action": "call", "server": "srv", "tool": "echo"}), dir.path())
            .await
            .unwrap_err()
            .to_string();
        assert!(err.contains("greencode-cli mcp auth srv"), "{err}");
        assert!(err.contains("headers.Authorization"), "{err}");
        set_test_home(None);
    }
}
