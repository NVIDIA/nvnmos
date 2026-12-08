// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

//! MXL transport session setup and activation.

use anyhow::Context;
use gstreamer as gst;
use uuid::Uuid;

use super::error::WithCode;
use super::types::Side;
use super::{
    ActivationAck, ActivationPlan, CommonSettings, FakeKind, InnerConfig, TransportConfig,
    caps_format,
};
use crate::domain::{self, DomainId};
use crate::flow_def::{self, FlowDefBuildInput, FlowDefOverrides, ValueOrigin};
use crate::types::FlowFormat;

/// Read the NMOS resource name from a flow_def transport file.
///
/// Used when the element already has a `transport-file` at NULL→READY.
/// Caps-only synthesis and deferred AddSender still require the name property.
pub(super) fn resource_name_from_transport_file(
    text: &str,
) -> Result<Option<String>, flow_def::FlowDefError> {
    flow_def::resource_name_from_transport(text)
}

pub(crate) fn synthesise_or_passthrough_mxl(
    cat: &gst::DebugCategory,
    element: &str,
    settings: &CommonSettings,
    domain_id: &DomainId,
    resolved: Option<String>,
) -> Result<Option<String>, anyhow::Error> {
    match (resolved, settings.caps.as_ref()) {
        (Some(text), Some(_)) => {
            gst::debug!(
                cat,
                "{element}: transport-file set; `caps` will be cross-checked against the file's `format`"
            );
            Ok(Some(text))
        }
        (Some(text), None) => Ok(Some(text)),
        (None, Some(caps)) => {
            let json = flow_def::from_caps(&FlowDefBuildInput {
                flow_id: &settings.mxl_flow_id,
                name: &settings.name,
                mxl_domain_id: domain_id,
                label: &settings.label,
                description: &settings.description,
                group_hint: &settings.group_hint,
                caps,
            })
            .with_context(|| format!("{element}: synthesising flow_def from caps"))
            .with_code(gst::ResourceError::Settings)?;
            if settings.mxl_flow_id.is_empty() {
                gst::debug!(
                    cat,
                    "{element}: synthesised flow_def from `caps` without \
                     top-level `id` (libnvnmos resolves the MXL flow id at activation; \
                     side={:?})",
                    settings.side,
                );
            } else {
                gst::info!(
                    cat,
                    "{element}: synthesised flow_def from `caps` (side={:?})",
                    settings.side,
                );
            }
            Ok(Some(json))
        }
        (None, None) => Ok(None),
    }
}

/// Synthesise configuring flow_def JSON and resolve the inner chain for
/// deferred MXL sender AddSender from fixated upstream peer caps.
pub(super) fn synthesise_deferred_sender_mxl(
    element: &str,
    settings: &CommonSettings,
    fixated: &gst::Caps,
) -> Result<(String, InnerConfig), anyhow::Error> {
    let domain_id =
        domain::resolve_mxl_domain_id(&settings.mxl_domain_id, &settings.mxl_domain_path)
            .with_context(|| {
                format!("{element}: resolving MXL Domain identity for deferred AddSender")
            })?;

    let json = flow_def::from_caps(&FlowDefBuildInput {
        flow_id: &settings.mxl_flow_id,
        name: &settings.name,
        mxl_domain_id: &domain_id,
        label: &settings.label,
        description: &settings.description,
        group_hint: &settings.group_hint,
        caps: fixated,
    })
    .with_context(|| format!("{element}: synthesising flow_def from peer caps"))
    .with_code(gst::CoreError::Negotiation)?;

    let flow = flow_def::resolve_mxl_flow_meta(
        &settings.mxl_flow_id,
        FlowFormat::from_caps(fixated),
        Some(&json),
    )
    .with_context(|| format!("{element}: resolving MXL flow id / format for deferred AddSender"))
    .with_code(gst::ResourceError::Settings)?;
    let inner = decide_inner_config_mxl(settings, &flow, Some(&json));
    let blocked = mxl_eager_blocked(&flow, &inner);
    let inner = super::apply_auto_activate_policy(&crate::CAT, element, settings, inner, blocked);
    Ok((json, inner))
}

pub(crate) fn property_overrides_mxl<'a>(
    settings: &'a CommonSettings,
    domain_id: &'a domain::DomainId,
) -> FlowDefOverrides<'a> {
    fn opt(s: &str) -> Option<&str> {
        if s.is_empty() { None } else { Some(s) }
    }
    let mxl_domain_id = if settings.mxl_domain_id.is_empty() {
        None
    } else {
        Some(domain_id)
    };
    FlowDefOverrides {
        flow_id: opt(&settings.mxl_flow_id),
        name: opt(&settings.name),
        label: opt(&settings.label),
        description: opt(&settings.description),
        group_hint: opt(&settings.group_hint),
        mxl_domain_id,
        caps_mode: settings.caps_mode,
    }
}

pub(super) fn log_flow_origin(cat: &gst::DebugCategory, field: &str, origin: ValueOrigin) {
    match origin {
        ValueOrigin::Property => {
            gst::debug!(cat, "{field} from property; no transport file constraint")
        }
        ValueOrigin::File => gst::info!(cat, "{field} taken from transport file"),
        ValueOrigin::Both => gst::debug!(cat, "{field} cross-checked against transport file"),
        ValueOrigin::None => gst::debug!(cat, "{field} not supplied by either source"),
    }
}

/// Deferrable MXL parameter still unavailable after [`decide_inner_config_mxl`].
/// A `Real` chain already has a concrete flow id (including one generated for
/// `auto-activate`); only dormant/incomplete chains can still be blocked.
fn mxl_eager_blocked(flow: &flow_def::FlowResolution, inner: &InnerConfig) -> Option<&'static str> {
    if matches!(inner, InnerConfig::Real(_)) {
        return None;
    }
    flow.id.is_empty().then_some("mxl-flow-id")
}

pub(crate) fn decide_inner_config_mxl(
    settings: &CommonSettings,
    flow: &flow_def::FlowResolution,
    transport_file: Option<&str>,
) -> InnerConfig {
    if settings.mxl_domain_path.is_empty() {
        return InnerConfig::Fake {
            kind: FakeKind::Misconfigured,
            detail: "`mxl-domain-path` unset".into(),
        };
    }

    // Empty `mxl-flow-id`: generate a UUID for unconstrained Sender + auto-activate
    // (Real chain / SyncResourceState only — configuring AddSender stays without
    // top-level `id`); otherwise wait for IS-05 or report missing config. Non-empty
    // id passes through as-is.
    let (flow_id, real_transport_file) = match (flow.id.as_str(), transport_file) {
        ("", None) => {
            return InnerConfig::Fake {
                kind: FakeKind::Misconfigured,
                detail: "`mxl-flow-id` unset (neither property nor transport file supplied it)"
                    .into(),
            };
        }
        ("", Some(transport_file)) if settings.side == Side::Sender && settings.auto_activate => {
            let flow_id = Uuid::new_v4().to_string();
            let spliced = flow_def::splice_overrides(
                transport_file,
                &FlowDefOverrides {
                    flow_id: Some(&flow_id),
                    ..FlowDefOverrides::default()
                },
            )
            .expect("configuring transport file already validated before auto-activate flow id generation");
            (flow_id, Some(spliced))
        }
        ("", Some(_)) => {
            return InnerConfig::Fake {
                kind: FakeKind::NotActive,
                detail:
                    "`mxl-flow-id` unset; waiting for IS-05 activation to supply the MXL flow id"
                        .into(),
            };
        }
        (flow_id, transport_file) => (flow_id.to_owned(), transport_file.map(str::to_owned)),
    };

    if settings.side == Side::Receiver && flow.format == FlowFormat::Unspecified {
        return InnerConfig::Fake {
            kind: FakeKind::Misconfigured,
            detail: "`caps` media-type unrecognised or unset on nmossrc \
                      (neither caps nor transport file pinned a flow format)"
                .into(),
        };
    }
    InnerConfig::Real(TransportConfig::Mxl {
        domain_path: settings.mxl_domain_path.clone(),
        flow_id,
        format: flow.format,
        transport_file: real_transport_file,
    })
}
pub(super) fn resolve_inner_config_mxl(
    cat: &gst::DebugCategory,
    element: &str,
    settings: &CommonSettings,
    resolved_transport_file: Option<String>,
) -> Result<(InnerConfig, Option<String>), anyhow::Error> {
    let domain_id =
        domain::resolve_mxl_domain_id(&settings.mxl_domain_id, &settings.mxl_domain_path)
            .with_context(|| format!("{element}: resolving MXL Domain identity"))?;
    match &domain_id {
        domain::DomainId::Concrete(id) => gst::info!(cat, "resolved mxl-domain-id `{id}`"),
        domain::DomainId::ApplicationResolved => gst::info!(
            cat,
            "no concrete mxl-domain-id resolved (neither the property nor `domain_def.json` \
             supplied one); the data plane uses `mxl-domain-path`",
        ),
    }

    let transport_file =
        synthesise_or_passthrough_mxl(cat, element, settings, &domain_id, resolved_transport_file)?;

    // Property-overrides-file: splice any user-set identity, metadata,
    // and Receiver capability properties (name, flow_id, mxl-domain-id,
    // label, description, receiver-caps-mode) into the transport file
    // before the daemon sees it. `caps` and `transport-caps` remain
    // cross-checked by `resolve_mxl_flow_meta` below — they describe
    // the essence shape and a mismatch is a real error.
    let transport_file = match transport_file {
        Some(text) => Some(
            flow_def::splice_overrides(&text, &property_overrides_mxl(settings, &domain_id))
                .with_context(|| {
                    format!("{element}: splicing property overrides into transport file")
                })
                .with_code(gst::ResourceError::Settings)?,
        ),
        None => None,
    };
    if let Some(text) = transport_file.as_deref() {
        match flow_def::mxl_domain_id_from_transport(text) {
            Ok(domain::DomainId::Concrete(id)) => gst::info!(
                cat,
                "{element}: configuring transport file carries mxl-domain-id `{id}`",
            ),
            Ok(domain::DomainId::ApplicationResolved) => gst::info!(
                cat,
                "{element}: configuring transport file leaves mxl-domain-id application-resolved",
            ),
            Err(e) => gst::error!(
                cat,
                "{element}: configuring transport file has a malformed mxl-domain-id tag \
                 ({e}); continuing, but activation will reject it",
            ),
        }
    }

    let caps_format = caps_format(settings);
    let flow = flow_def::resolve_mxl_flow_meta(
        &settings.mxl_flow_id,
        caps_format,
        transport_file.as_deref(),
    )
    .with_context(|| format!("{element}: resolving MXL flow id / format"))
    .with_code(gst::ResourceError::Settings)?;
    log_flow_origin(cat, "mxl-flow-id", flow.id_origin);
    log_flow_origin(cat, "caps format", flow.format_origin);
    let inner = decide_inner_config_mxl(settings, &flow, transport_file.as_deref());
    let blocked = mxl_eager_blocked(&flow, &inner);
    let inner = super::apply_auto_activate_policy(cat, element, settings, inner, blocked);
    // Deferred-mode case (sender only): no resource is going to be
    // added at NULL→READY because neither `transport-file*` nor
    // `caps` was supplied. Keep the fake chain so we don't bring
    // `mxlsink` up against an un-added Flow (which would fail to
    // preroll); the inner is swapped to `mxlsink` only after
    // `add_deferred_sender` calls AddSender at READY→PAUSED.
    let inner = if transport_file.is_none()
        && settings.side == Side::Sender
        && matches!(inner, InnerConfig::Real(_))
    {
        InnerConfig::Fake {
            kind: FakeKind::NotConfigured,
            detail: String::new(),
        }
    } else {
        inner
    };

    Ok((inner, transport_file))
}
pub(super) fn resolve_activation_inner_mxl(
    cat: &gst::DebugCategory,
    element: &str,
    settings: &CommonSettings,
    transport_file: &str,
) -> Result<InnerConfig, Box<ActivationPlan>> {
    // The data plane needs a local Domain path; without it this host
    // can't bring up mxlsink/mxlsrc, so ack-fail rather than silently
    // running a fake chain.
    if settings.mxl_domain_path.is_empty() {
        return Err(Box::new(ActivationPlan {
            inner: InnerConfig::Fake {
                kind: FakeKind::Misconfigured,
                detail: "`mxl-domain-path` unset".into(),
            },
            ack: ActivationAck::Failure {
                reason: format!(
                    "{element}: activation rejected — `mxl-domain-path` is required to bring up \
                     the MXL data plane on this host",
                ),
            },
        }));
    }

    // Read the Domain id the daemon put in the activation transport file.
    let file_domain = match flow_def::mxl_domain_id_from_transport(transport_file) {
        Ok(domain) => domain,
        Err(e) => {
            return Err(Box::new(ActivationPlan {
                inner: InnerConfig::Fake {
                    kind: FakeKind::Misconfigured,
                    detail: "mxl-domain-id tag parse failed".into(),
                },
                ack: ActivationAck::Failure {
                    reason: format!(
                        "{element}: parsing MXL domain id from activation transport \
                         file: {e}",
                    ),
                },
            }));
        }
    };

    // If both the activation file and this host's `domain_def.json`
    // name a concrete Domain, they must agree — a mismatch means the
    // activation targets a different Domain than this host serves.
    if let DomainId::Concrete(file_id) = &file_domain {
        if let Ok(Some(path_id)) =
            domain::read_domain_def_id(std::path::Path::new(&settings.mxl_domain_path))
        {
            if path_id != *file_id {
                return Err(Box::new(ActivationPlan {
                    inner: InnerConfig::Fake {
                        kind: FakeKind::Misconfigured,
                        detail: "activation domain id disagrees with domain_def.json".into(),
                    },
                    ack: ActivationAck::Failure {
                        reason: format!(
                            "{element}: activation transport file advertises MXL domain id \
                             `{file_id}`, but `domain_def.json` at `{}` declares `{path_id}`",
                            settings.mxl_domain_path,
                        ),
                    },
                }));
            }
        }
    }

    // Log which Domain the activation resolved to (diagnostic only).
    match &file_domain {
        DomainId::ApplicationResolved => gst::debug!(
            cat,
            "{element}: activation transport file leaves MXL domain application-resolved; \
             using `mxl-domain-path` locally",
        ),
        DomainId::Concrete(id) => gst::debug!(
            cat,
            "{element}: activation transport file advertises MXL domain id `{id}`",
        ),
    }

    // Resolve the flow id / format from the transport file, which is
    // authoritative at activation. Pass an empty `property_id` so the
    // file always wins silently (the element's `mxl-flow-id` property
    // is just a NULL→READY default; an IS-05 PATCH legitimately
    // replaces it). The `caps` format cross-check stays because a v210
    // video activation arriving at an `nmossrc` configured for audio
    // is a real misconfiguration the element must ack-fail.
    let flow =
        match flow_def::resolve_mxl_flow_meta("", caps_format(settings), Some(transport_file)) {
            Ok(r) => r,
            Err(e) => {
                return Err(Box::new(ActivationPlan {
                    inner: InnerConfig::Fake {
                        kind: FakeKind::Misconfigured,
                        detail: "flow_def resolution failed".into(),
                    },
                    ack: ActivationAck::Failure {
                        reason: format!(
                            "{element}: resolving MXL flow id / format from activation \
                         transport file: {e:#}"
                        ),
                    },
                }));
            }
        };

    // A Receiver's activation transport file is its own flow_def with the
    // active flow id spliced in, so it does not describe the Sender's flow.
    // When that flow already exists in the Domain, its format must match.
    // An absent flow may still be being created; `mxlsrc` waits for it.
    if settings.side == Side::Receiver && flow.format != FlowFormat::Unspecified {
        let existing =
            read_existing_flow_format(&settings.mxl_domain_path, &flow.id).map_err(|e| {
                Box::new(ActivationPlan {
                    inner: InnerConfig::Fake {
                        kind: FakeKind::Misconfigured,
                        detail: "activated MXL flow has an invalid flow_def".into(),
                    },
                    ack: ActivationAck::Failure {
                        reason: format!("{element}: activation rejected — {e:#}"),
                    },
                })
            })?;
        if let Some(existing) = existing {
            if existing != flow.format {
                let urn = |format: FlowFormat| format.as_format_urn().unwrap_or("unspecified");
                return Err(Box::new(ActivationPlan {
                    inner: InnerConfig::Fake {
                        kind: FakeKind::Misconfigured,
                        detail: "activated MXL flow has a different format".into(),
                    },
                    ack: ActivationAck::Failure {
                        reason: format!(
                            "{element}: activation rejected — MXL flow `{}` has format `{}`, \
                             but this Receiver's format is `{}`",
                            flow.id,
                            urn(existing),
                            urn(flow.format),
                        ),
                    },
                }));
            }
        }
    }

    // Build the real inner chain (or a fake one if the flow is still
    // incomplete) from the activation-resolved flow.
    Ok(decide_inner_config_mxl(
        settings,
        &flow,
        Some(transport_file),
    ))
}

/// Format of the flow `flow_id` in the MXL Domain at `domain_path`, read
/// from its `<flow_id>.mxl-flow/flow_def.json`. `Ok(None)` when the flow id
/// is not a UUID or the flow does not exist.
///
/// This relies on every writer creating flows with the MXL SDK. The SDK
/// writes `flow_def.json` into a temporary directory and publishes the
/// flow directory with an atomic rename, so a `flow_def.json` that exists
/// is complete. It is an error if that file cannot be read or parsed, or
/// has no `format` or an unknown one. The SDK requires a supported `format`.
fn read_existing_flow_format(
    domain_path: &str,
    flow_id: &str,
) -> Result<Option<FlowFormat>, anyhow::Error> {
    if Uuid::parse_str(flow_id).is_err() {
        return Ok(None);
    }
    let path = std::path::Path::new(domain_path)
        .join(format!("{flow_id}.mxl-flow"))
        .join("flow_def.json");
    let text = match std::fs::read_to_string(&path) {
        Ok(text) => text,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(e) => {
            return Err(anyhow::Error::new(e).context(format!("reading `{}`", path.display())));
        }
    };
    let format = flow_def::read_flow_def_meta(&text)
        .with_context(|| format!("parsing `{}`", path.display()))?
        .format;
    if format == FlowFormat::Unspecified {
        anyhow::bail!("`{}` has no `format`", path.display());
    }
    Ok(Some(format))
}

#[cfg(test)]
mod tests {
    use super::super::support::*;
    use super::super::*;
    use super::*;
    use std::sync::Mutex;

    fn concrete_domain() -> DomainId {
        DomainId::Concrete(DOMAIN_ID.to_owned())
    }

    fn domain_id_for(settings: &CommonSettings) -> domain::DomainId {
        domain::resolve_mxl_domain_id(&settings.mxl_domain_id, &settings.mxl_domain_path)
            .expect("test settings must resolve MXL domain id")
    }

    mod transport_config {
        use super::*;

        #[test]
        fn transport_file_mxl_present() {
            let tc = TransportConfig::Mxl {
                domain_path: "/var/lib/mxl/x".to_owned(),
                flow_id: FLOW_ID_A.to_owned(),
                format: FlowFormat::Video,
                transport_file: Some("payload".to_owned()),
            };
            assert_eq!(tc.transport_file(), Some("payload"));
        }

        #[test]
        fn transport_file_mxl_absent() {
            let tc = TransportConfig::Mxl {
                domain_path: "/var/lib/mxl/x".to_owned(),
                flow_id: FLOW_ID_A.to_owned(),
                format: FlowFormat::Video,
                transport_file: None,
            };
            assert_eq!(tc.transport_file(), None);
        }
    }

    #[test]
    fn setup_property_overrides_file_flow_id() {
        let s = CommonSettings {
            mxl_flow_id: FLOW_ID_B.to_owned(),
            ..settings(Side::Sender)
        };
        let domain_id = domain_id_for(&s);
        let overrides = super::property_overrides_mxl(&s, &domain_id);
        let spliced = flow_def::splice_overrides(&video_flow_def(FLOW_ID_A), &overrides).unwrap();
        let v: serde_json::Value = serde_json::from_str(&spliced).unwrap();
        assert_eq!(v["id"], FLOW_ID_B);
        // Subsequent resolve_mxl_flow_meta with property==B and
        // file==B agrees silently; the previous "hard error on
        // mismatch" branch is no longer reachable from the setup
        // path.
        let resolved =
            flow_def::resolve_mxl_flow_meta(FLOW_ID_B, FlowFormat::Video, Some(&spliced)).unwrap();
        assert_eq!(resolved.id, FLOW_ID_B);
        assert_eq!(resolved.id_origin, flow_def::ValueOrigin::Both);
    }

    #[test]
    fn unconstrained_sender_auto_activate_generates_flow_id() {
        let s = CommonSettings {
            auto_activate: true,
            caps: Some(video_caps()),
            ..settings(Side::Sender)
        };
        let (inner, configuring) =
            resolve_inner_config_mxl(&cat(), "nmossink", &s, None).expect("MXL setup");
        let configuring = configuring.expect("caps synthesis");
        let configuring: serde_json::Value =
            serde_json::from_str(&configuring).expect("configuring flow_def");
        assert!(
            configuring.get("id").is_none(),
            "AddSender flow_def must remain unconstrained"
        );

        match inner {
            InnerConfig::Real(TransportConfig::Mxl {
                flow_id,
                transport_file: Some(real),
                ..
            }) => {
                let parsed = Uuid::parse_str(&flow_id).expect("generated UUID");
                assert_eq!(parsed.get_version_num(), 4);
                let real: serde_json::Value = serde_json::from_str(&real).expect("real flow_def");
                assert_eq!(real["id"], flow_id);
            }
            other => panic!("expected eager unconstrained Sender to be Real(Mxl), got {other:?}"),
        }
    }

    #[test]
    fn constrained_sender_auto_activate_keeps_explicit_flow_id() {
        let s = CommonSettings {
            auto_activate: true,
            caps: Some(video_caps()),
            mxl_flow_id: FLOW_ID_A.to_owned(),
            ..settings(Side::Sender)
        };
        let (inner, configuring) =
            resolve_inner_config_mxl(&cat(), "nmossink", &s, None).expect("MXL setup");
        let configuring = configuring.expect("caps synthesis");
        let configuring_value: serde_json::Value =
            serde_json::from_str(&configuring).expect("configuring flow_def");
        assert_eq!(configuring_value["id"], FLOW_ID_A);

        match inner {
            InnerConfig::Real(TransportConfig::Mxl {
                flow_id,
                transport_file: Some(real),
                ..
            }) => {
                assert_eq!(flow_id, FLOW_ID_A);
                assert_eq!(real, configuring);
            }
            other => panic!("expected eager constrained Sender to be Real(Mxl), got {other:?}"),
        }
    }

    #[test]
    fn unconstrained_sender_without_auto_activate_stays_dormant() {
        let s = CommonSettings {
            caps: Some(video_caps()),
            ..settings(Side::Sender)
        };
        let (inner, configuring) =
            resolve_inner_config_mxl(&cat(), "nmossink", &s, None).expect("MXL setup");
        let configuring: serde_json::Value =
            serde_json::from_str(&configuring.expect("caps synthesis"))
                .expect("configuring flow_def");
        assert!(configuring.get("id").is_none());
        assert!(matches!(
            inner,
            InnerConfig::Fake {
                kind: FakeKind::NotActive,
                ..
            }
        ));
    }

    #[test]
    fn deactivation_is_fake_success() {
        let plan = make_activation_plan(
            &cat(),
            "nmossink",
            &settings(Side::Sender),
            &req(Side::Sender, None),
        );
        assert!(matches!(plan.inner, InnerConfig::Fake { .. }));
        assert!(matches!(plan.ack, ActivationAck::Success));
    }

    #[test]
    fn side_mismatch_is_failure() {
        let plan = make_activation_plan(
            &cat(),
            "nmossink",
            &settings(Side::Sender),
            &req(Side::Receiver, Some(&video_flow_def(FLOW_ID_A))),
        );
        assert!(matches!(plan.inner, InnerConfig::Fake { .. }));
        match plan.ack {
            ActivationAck::Failure { reason } => assert!(
                reason.contains("side mismatch") || reason.contains("does not match"),
                "expected side-mismatch reason: {reason}"
            ),
            ActivationAck::Success => panic!("expected failure ack on side mismatch"),
        }
    }

    #[test]
    fn nmossrc_caps_st2038_drives_data_format() {
        use std::str::FromStr;
        init_gst();
        let caps = gst::Caps::from_str("meta/x-st-2038,framerate=30/1").expect("static caps parse");
        let s = CommonSettings {
            mxl_flow_id: FLOW_ID_A.to_owned(),
            caps: Some(caps),
            ..settings(Side::Receiver)
        };
        let plan = make_activation_plan(
            &cat(),
            "nmossrc",
            &s,
            &req(
                Side::Receiver,
                Some(
                    r#"{"id":"00000000-0000-0000-0000-000000000001","format":"urn:x-nmos:format:data"}"#,
                ),
            ),
        );
        match plan.inner {
            InnerConfig::Real(TransportConfig::Mxl { format, .. }) => {
                assert_eq!(format, FlowFormat::Data)
            }
            InnerConfig::Real(TransportConfig::Udp { .. })
            | InnerConfig::Real(TransportConfig::NvDsUdp { .. }) => {
                panic!("expected Real(Mxl(data)), got Real(RTP transport)")
            }
            InnerConfig::Fake { kind, .. } => {
                panic!("expected Real(Mxl(data)), got Fake({kind})")
            }
        }
        assert!(matches!(plan.ack, ActivationAck::Success));
    }

    #[test]
    fn nmossrc_caps_unset_falls_back_to_fake() {
        // Receiver with neither `caps` nor a transport file `format`
        // can't pick a `mxlsrc` slot, so it stays on the fake chain.
        let s = CommonSettings {
            mxl_flow_id: FLOW_ID_A.to_owned(),
            ..settings(Side::Receiver)
        };
        let plan = make_activation_plan(
            &cat(),
            "nmossrc",
            &s,
            &req(
                Side::Receiver,
                Some(r#"{"id":"00000000-0000-0000-0000-000000000001"}"#),
            ),
        );
        match plan.inner {
            InnerConfig::Fake { kind, detail } => {
                assert_eq!(kind, FakeKind::Misconfigured);
                assert!(
                    detail.contains("caps") && detail.contains("flow format"),
                    "expected caps-driven detail: {detail}",
                );
            }
            InnerConfig::Real(_) => panic!("expected Fake, got Real"),
        }
    }

    #[test]
    fn happy_path_video_is_real_success() {
        let s = CommonSettings {
            mxl_flow_id: FLOW_ID_A.to_owned(),
            caps: Some(video_caps()),
            ..settings(Side::Receiver)
        };
        let plan = make_activation_plan(
            &cat(),
            "nmossrc",
            &s,
            &req(Side::Receiver, Some(&video_flow_def(FLOW_ID_A))),
        );
        match plan.inner {
            InnerConfig::Real(TransportConfig::Mxl {
                domain_path,
                flow_id,
                format,
                transport_file,
            }) => {
                assert_eq!(domain_path, "/var/lib/mxl/domain-a");
                assert_eq!(flow_id, FLOW_ID_A);
                assert_eq!(format, FlowFormat::Video);
                assert!(
                    transport_file.is_some(),
                    "make_activation_plan must thread req.transport_file into InnerConfig",
                );
            }
            InnerConfig::Real(TransportConfig::Udp { .. })
            | InnerConfig::Real(TransportConfig::NvDsUdp { .. }) => {
                panic!("expected Real(Mxl), got Real(RTP transport)")
            }
            InnerConfig::Fake { kind, .. } => panic!("expected Real(Mxl), got Fake({kind})"),
        }
        assert!(matches!(plan.ack, ActivationAck::Success));
    }

    mod existing_flow_format {
        use super::*;

        fn domain_with_flow_def(flow_def: Option<&str>) -> tempfile::TempDir {
            let domain = tempfile::tempdir().expect("temp MXL domain");
            if let Some(flow_def) = flow_def {
                let flow_dir = domain.path().join(format!("{FLOW_ID_A}.mxl-flow"));
                std::fs::create_dir(&flow_dir).expect("flow directory");
                std::fs::write(flow_dir.join("flow_def.json"), flow_def).expect("flow_def.json");
            }
            domain
        }

        fn activate_video_receiver(domain: &tempfile::TempDir) -> ActivationPlan {
            let s = CommonSettings {
                mxl_domain_path: domain.path().to_str().expect("UTF-8 path").to_owned(),
                mxl_flow_id: FLOW_ID_A.to_owned(),
                caps: Some(video_caps()),
                ..settings(Side::Receiver)
            };
            make_activation_plan(
                &cat(),
                "nmossrc",
                &s,
                &req(Side::Receiver, Some(&video_flow_def(FLOW_ID_A))),
            )
        }

        #[test]
        fn activation_to_existing_flow_with_other_format_fails() {
            let domain = domain_with_flow_def(Some(&format!(
                r#"{{"id":"{FLOW_ID_A}","format":"urn:x-nmos:format:audio","media_type":"audio/float32"}}"#
            )));
            let plan = activate_video_receiver(&domain);
            assert!(matches!(plan.inner, InnerConfig::Fake { .. }));
            match plan.ack {
                ActivationAck::Failure { reason } => assert!(
                    reason.contains("urn:x-nmos:format:audio")
                        && reason.contains("urn:x-nmos:format:video"),
                    "reason must name both formats: {reason}"
                ),
                ActivationAck::Success => panic!("expected failure ack for an audio flow"),
            }
        }

        #[test]
        fn activation_to_existing_flow_with_repeated_other_format_fails() {
            // MXL 1.1.0's mxlsink writes `format` twice.
            let domain = domain_with_flow_def(Some(&format!(
                r#"{{"id":"{FLOW_ID_A}","format":"urn:x-nmos:format:audio","media_type":"audio/float32","format":"urn:x-nmos:format:audio"}}"#
            )));
            let plan = activate_video_receiver(&domain);
            assert!(matches!(plan.inner, InnerConfig::Fake { .. }));
            match plan.ack {
                ActivationAck::Failure { reason } => assert!(
                    reason.contains("urn:x-nmos:format:audio")
                        && reason.contains("urn:x-nmos:format:video"),
                    "reason must name both formats: {reason}"
                ),
                ActivationAck::Success => panic!("expected failure ack for an audio flow"),
            }
        }

        #[test]
        fn activation_to_existing_flow_with_same_format_succeeds() {
            let domain = domain_with_flow_def(Some(&video_flow_def(FLOW_ID_A)));
            let plan = activate_video_receiver(&domain);
            assert!(matches!(
                plan.inner,
                InnerConfig::Real(TransportConfig::Mxl { .. })
            ));
            assert!(matches!(plan.ack, ActivationAck::Success));
        }

        #[test]
        fn activation_to_absent_flow_succeeds() {
            let domain = domain_with_flow_def(None);
            let plan = activate_video_receiver(&domain);
            assert!(
                matches!(plan.inner, InnerConfig::Real(TransportConfig::Mxl { .. })),
                "expected Real(Mxl), got {:?}",
                plan.inner
            );
            assert!(matches!(plan.ack, ActivationAck::Success));
        }

        #[test]
        fn activation_to_existing_flow_with_invalid_flow_def_fails() {
            for flow_def in [
                "not json".to_owned(),
                format!(r#"{{"id":"{FLOW_ID_A}","media_type":"video/v210"}}"#),
                format!(r#"{{"id":"{FLOW_ID_A}","format":"urn:x-nmos:format:bogus"}}"#),
            ] {
                let domain = domain_with_flow_def(Some(&flow_def));
                let plan = activate_video_receiver(&domain);
                assert!(
                    matches!(plan.inner, InnerConfig::Fake { .. }),
                    "expected Fake for flow_def {flow_def:?}, got {:?}",
                    plan.inner
                );
                match plan.ack {
                    ActivationAck::Failure { reason } => assert!(
                        reason.contains("flow_def.json"),
                        "reason must name the flow_def.json: {reason}"
                    ),
                    ActivationAck::Success => {
                        panic!("expected failure ack for flow_def {flow_def:?}")
                    }
                }
            }
        }

        #[test]
        fn activation_to_existing_flow_with_unreadable_flow_def_fails() {
            // A directory fails to read even for root, unlike a file
            // without read permission.
            let domain = domain_with_flow_def(None);
            std::fs::create_dir_all(
                domain
                    .path()
                    .join(format!("{FLOW_ID_A}.mxl-flow"))
                    .join("flow_def.json"),
            )
            .expect("flow_def.json directory");
            let plan = activate_video_receiver(&domain);
            assert!(
                matches!(plan.inner, InnerConfig::Fake { .. }),
                "expected Fake, got {:?}",
                plan.inner
            );
            match plan.ack {
                ActivationAck::Failure { reason } => assert!(
                    reason.contains("reading") && reason.contains("flow_def.json"),
                    "reason must name the unreadable flow_def.json: {reason}"
                ),
                ActivationAck::Success => panic!("expected failure ack"),
            }
        }
    }

    /// IS-05 PATCHes legitimately replace the flow id the element
    /// was configured with at NULL→READY. The activation's
    /// transport file is authoritative, so the activation must
    /// silently succeed and the inner be reconfigured against the
    /// new flow id.
    #[test]
    fn activation_flow_id_overrides_element_property() {
        let s = CommonSettings {
            mxl_flow_id: FLOW_ID_B.to_owned(),
            ..settings(Side::Sender)
        };
        let plan = make_activation_plan(
            &cat(),
            "nmossink",
            &s,
            &req(Side::Sender, Some(&video_flow_def(FLOW_ID_A))),
        );
        match (&plan.inner, &plan.ack) {
            (InnerConfig::Real(TransportConfig::Mxl { flow_id, .. }), ActivationAck::Success) => {
                assert_eq!(flow_id, FLOW_ID_A, "activation file's id must win");
            }
            other => panic!("expected ack-success + inner using FLOW_ID_A, got: {other:?}"),
        }
    }

    #[test]
    fn domain_path_unset_is_failure_with_activation_transport_file() {
        // Activation supplies the spliced transport file, but this
        // host has no `mxl-domain-path` so the element can't bring
        // up mxlsink/mxlsrc. Per design: fake chain + failure ack.
        let s = CommonSettings {
            mxl_domain_path: String::new(),
            mxl_flow_id: FLOW_ID_A.to_owned(),
            ..settings(Side::Sender)
        };
        let plan = make_activation_plan(
            &cat(),
            "nmossink",
            &s,
            &req(Side::Sender, Some(&video_flow_def(FLOW_ID_A))),
        );
        match plan.inner {
            InnerConfig::Fake { kind, detail } => {
                assert_eq!(kind, FakeKind::Misconfigured);
                assert!(
                    detail.contains("mxl-domain-path"),
                    "expected mxl-domain-path detail: {detail}",
                );
            }
            InnerConfig::Real(_) => panic!("expected Fake when mxl-domain-path unset"),
        }
        match plan.ack {
            ActivationAck::Failure { reason } => assert!(
                reason.contains("mxl-domain-path") && reason.contains("activation rejected"),
                "expected user-facing failure reason: {reason}",
            ),
            ActivationAck::Success => panic!(
                "expected failure ack when activation can't be honoured locally; got Success",
            ),
        }
    }

    #[test]
    fn application_resolved_activation_uses_domain_path() {
        let s = CommonSettings {
            mxl_domain_id: String::new(),
            mxl_flow_id: FLOW_ID_A.to_owned(),
            caps: Some(video_caps()),
            ..settings(Side::Receiver)
        };
        let flow_def = format!(
            r#"{{"id":"{FLOW_ID_A}","format":"urn:x-nmos:format:video","tags":{{"urn:x-nvnmos:tag:mxl-domain-id":[""]}}}}"#
        );
        let plan =
            make_activation_plan(&cat(), "nmossrc", &s, &req(Side::Receiver, Some(&flow_def)));
        match plan.inner {
            InnerConfig::Real(TransportConfig::Mxl {
                domain_path,
                flow_id,
                ..
            }) => {
                assert_eq!(domain_path, "/var/lib/mxl/domain-a");
                assert_eq!(flow_id, FLOW_ID_A);
            }
            InnerConfig::Fake { kind, detail } => {
                panic!(
                    "expected Real(Mxl) for application-resolved domain, got Fake({kind}: {detail})"
                )
            }
            other => panic!("unexpected inner config: {other:?}"),
        }
        assert!(matches!(plan.ack, ActivationAck::Success));
    }

    #[test]
    fn domain_id_unresolvable_is_failure() {
        let s = CommonSettings {
            mxl_domain_id: String::new(),
            mxl_domain_path: String::new(),
            mxl_flow_id: FLOW_ID_A.to_owned(),
            ..settings(Side::Sender)
        };
        let plan = make_activation_plan(
            &cat(),
            "nmossink",
            &s,
            &req(Side::Sender, Some(&video_flow_def(FLOW_ID_A))),
        );
        match plan.ack {
            ActivationAck::Failure { reason } => assert!(
                reason.contains("mxl-domain-path"),
                "expected mxl-domain-path failure reason: {reason}",
            ),
            ActivationAck::Success => {
                panic!("expected failure ack when mxl-domain-path is unset")
            }
        }
    }

    #[test]
    fn bad_transport_file_json_is_failure() {
        let s = CommonSettings {
            mxl_flow_id: FLOW_ID_A.to_owned(),
            ..settings(Side::Sender)
        };
        let plan =
            make_activation_plan(&cat(), "nmossink", &s, &req(Side::Sender, Some("not json")));
        assert!(matches!(plan.inner, InnerConfig::Fake { .. }));
        assert!(matches!(plan.ack, ActivationAck::Failure { .. }));
    }

    mod add_deferred_sender {
        use super::*;
        use std::str::FromStr;

        fn no_session() -> Mutex<Option<crate::daemon::SessionPhase<Session>>> {
            Mutex::new(None)
        }

        fn good_caps() -> gst::Caps {
            init_gst();
            gst::Caps::from_str(
                "video/x-raw,format=v210,width=1920,height=1080,framerate=50/1,\
                 interlace-mode=progressive,pixel-aspect-ratio=1/1",
            )
            .expect("static caps parse")
        }

        fn sender_settings() -> CommonSettings {
            CommonSettings {
                mxl_flow_id: FLOW_ID_A.to_owned(),
                ..settings(Side::Sender)
            }
        }

        #[test]
        fn empty_caps_is_error() {
            init_gst();
            let res = add_deferred_sender(
                &cat(),
                "nmossink",
                &sender_settings(),
                &no_session(),
                gst::Caps::new_empty(),
            );
            let err = res.expect_err("empty caps must be rejected");
            assert!(
                format!("{err:#}").contains("offered no caps"),
                "expected EMPTY-caps reason: {err:#}"
            );
        }

        #[test]
        fn any_caps_is_error() {
            init_gst();
            let res = add_deferred_sender(
                &cat(),
                "nmossink",
                &sender_settings(),
                &no_session(),
                gst::Caps::new_any(),
            );
            let err = res.expect_err("ANY caps must be rejected");
            assert!(
                format!("{err:#}").contains("ANY caps"),
                "expected ANY-caps reason: {err:#}"
            );
        }

        #[test]
        fn wrong_side_is_error() {
            // Receiver deferred mode is explicitly out of scope.
            let s = CommonSettings {
                side: Side::Receiver,
                ..sender_settings()
            };
            let res = add_deferred_sender(&cat(), "nmossrc", &s, &no_session(), good_caps());
            let err = res.expect_err("receiver deferred mode is out of scope");
            assert!(
                format!("{err:#}").contains("sender-only"),
                "expected sender-only reason: {err:#}"
            );
        }

        #[test]
        fn missing_domain_path_is_error() {
            let s = CommonSettings {
                mxl_domain_id: String::new(),
                mxl_domain_path: String::new(),
                ..sender_settings()
            };
            let res = add_deferred_sender(&cat(), "nmossink", &s, &no_session(), good_caps());
            let err = res.expect_err("missing mxl-domain-path must be rejected");
            assert!(
                format!("{err:#}").contains("mxl-domain-path"),
                "expected mxl-domain-path reason: {err:#}"
            );
        }

        #[test]
        fn missing_flow_id_still_synthesises_for_deferred_add_sender() {
            let s = CommonSettings {
                mxl_flow_id: String::new(),
                ..sender_settings()
            };
            let caps = good_caps();
            let json = flow_def::from_caps(&FlowDefBuildInput {
                flow_id: &s.mxl_flow_id,
                name: &s.name,
                mxl_domain_id: &concrete_domain(),
                label: &s.label,
                description: &s.description,
                group_hint: &s.group_hint,
                caps: &caps,
            })
            .expect("deferred AddSender may synthesise without mxl-flow-id");
            let v = serde_json::from_str::<serde_json::Value>(&json).expect("json");
            assert!(v.get("id").is_none());
        }

        #[test]
        fn unconstrained_auto_activate_generates_deferred_flow_id() {
            let s = CommonSettings {
                auto_activate: true,
                mxl_flow_id: String::new(),
                ..sender_settings()
            };
            let (configuring, inner) = synthesise_deferred_sender_mxl("nmossink", &s, &good_caps())
                .expect("deferred synthesis");
            let configuring: serde_json::Value =
                serde_json::from_str(&configuring).expect("configuring flow_def");
            assert!(
                configuring.get("id").is_none(),
                "AddSender flow_def must remain unconstrained"
            );

            match inner {
                InnerConfig::Real(TransportConfig::Mxl {
                    flow_id,
                    transport_file: Some(real),
                    ..
                }) => {
                    let parsed = Uuid::parse_str(&flow_id).expect("generated UUID");
                    assert_eq!(parsed.get_version_num(), 4);
                    let real: serde_json::Value =
                        serde_json::from_str(&real).expect("real flow_def");
                    assert_eq!(real["id"], flow_id);
                }
                other => {
                    panic!("expected eager unconstrained Sender to be Real(Mxl), got {other:?}")
                }
            }
        }

        #[test]
        fn unsupported_caps_shape_is_error_via_builder() {
            // I420 isn't in the MXL pad template; the builder must
            // reject it, and the user is expected to add a capsfilter.
            init_gst();
            let caps = gst::Caps::from_str("video/x-raw,format=I420,width=1920,height=1080")
                .expect("static caps parse");
            let res =
                add_deferred_sender(&cat(), "nmossink", &sender_settings(), &no_session(), caps);
            let err = res.expect_err("unsupported caps must be rejected");
            // exact message is owned by from_caps; we just want
            // the synthesis-context wrapper to be present.
            assert!(
                format!("{err:#}").contains("synthesising flow_def"),
                "expected synthesis context in error: {err:#}"
            );
        }

        #[test]
        fn no_open_session_is_error() {
            // Caps are valid and validation passes; we should reach
            // the session-take step and surface a clear error.
            let res = add_deferred_sender(
                &cat(),
                "nmossink",
                &sender_settings(),
                &no_session(),
                good_caps(),
            );
            let err = res.expect_err("missing session must be reported");
            assert!(
                format!("{err:#}").contains("no open session"),
                "expected no-open-session reason: {err:#}"
            );
        }
    }

    mod synthesis {
        use super::*;

        fn parse(json: &str) -> serde_json::Value {
            serde_json::from_str(json).expect("synthesised JSON must parse")
        }

        /// Empty `mxl-domain-id` with only `mxl-domain-path` advertises
        /// application-resolved domain (`[""]` tag) in the flow_def.
        #[test]
        fn application_resolved_domain_emits_empty_string_marker() {
            let s = CommonSettings {
                mxl_domain_id: String::new(),
                mxl_flow_id: FLOW_ID_A.to_owned(),
                caps: Some(video_caps()),
                ..settings(Side::Receiver)
            };
            let domain = DomainId::ApplicationResolved;
            let out = super::synthesise_or_passthrough_mxl(&cat(), "nmossrc", &s, &domain, None)
                .expect("synthesis must succeed")
                .expect("caps synthesis must yield json");
            let v = parse(&out);
            assert_eq!(
                v["tags"]["urn:x-nvnmos:tag:mxl-domain-id"],
                serde_json::json!([""])
            );
        }

        /// Caps + `mxl-flow-id` on a Receiver synthesises a configuring
        /// flow_def the daemon can use to advertise constrained Receiver
        /// Caps on IS-04. The synthesised shape matches what the
        /// equivalent Sender call would produce — `from_caps`
        /// is symmetric.
        #[test]
        fn receiver_caps_and_flow_id_synthesise_flow_def() {
            let s = CommonSettings {
                mxl_flow_id: FLOW_ID_A.to_owned(),
                name: "video-receiver".to_owned(),
                label: "Studio A camera".to_owned(),
                description: "v210 1080p50".to_owned(),
                caps: Some(video_caps()),
                ..settings(Side::Receiver)
            };
            let out = super::synthesise_or_passthrough_mxl(
                &cat(),
                "nmossrc",
                &s,
                &concrete_domain(),
                None,
            )
            .expect("synthesis must succeed");
            let text =
                out.expect("Receiver synthesis must yield Some(json) when caps + flow id are set");
            let v = parse(&text);
            assert_eq!(v["id"], FLOW_ID_A);
            assert_eq!(v["format"], "urn:x-nmos:format:video");
            assert_eq!(v["media_type"], "video/v210");
            assert_eq!(v["label"], "Studio A camera");
            assert_eq!(v["description"], "v210 1080p50");
            assert_eq!(v["tags"]["urn:x-nvnmos:tag:name"][0], "video-receiver");
            assert_eq!(v["tags"]["urn:x-nvnmos:tag:mxl-domain-id"][0], DOMAIN_ID);
        }

        /// Caps without `mxl-flow-id` still synthesise a configuring
        /// flow_def (top-level `id` omitted) for AddReceiver.
        #[test]
        fn receiver_caps_without_flow_id_synthesises_configuring_flow_def() {
            let s = CommonSettings {
                caps: Some(video_caps()),
                ..settings(Side::Receiver)
            };
            assert!(s.mxl_flow_id.is_empty(), "test precondition");
            let out = super::synthesise_or_passthrough_mxl(
                &cat(),
                "nmossrc",
                &s,
                &concrete_domain(),
                None,
            )
            .expect("absent flow id must not error");
            let text = out.expect("Receiver without flow id must synthesise configuring flow_def");
            let v = parse(&text);
            assert!(v.get("id").is_none());
            assert_eq!(v["format"], "urn:x-nmos:format:video");
        }

        /// Receiver with configuring flow_def but no flow id keeps a
        /// fake inner chain until IS-05 activation supplies one.
        #[test]
        fn receiver_without_flow_id_keeps_fake_inner() {
            let s = CommonSettings {
                caps: Some(video_caps()),
                ..settings(Side::Receiver)
            };
            let synth = super::synthesise_or_passthrough_mxl(
                &cat(),
                "nmossrc",
                &s,
                &concrete_domain(),
                None,
            )
            .expect("synthesis")
            .expect("some json");
            let flow =
                flow_def::resolve_mxl_flow_meta("", FlowFormat::Video, Some(&synth)).unwrap();
            let inner = super::decide_inner_config_mxl(&s, &flow, Some(&synth));
            match inner {
                InnerConfig::Fake { kind, .. } => assert_eq!(kind, FakeKind::NotActive),
                InnerConfig::Real(_) => panic!("must not build mxlsrc without mxl-flow-id"),
            }
        }

        /// Sender synthesis still works the same way. Sanity check
        /// against future refactors of the shared arm.
        #[test]
        fn sender_caps_and_flow_id_synthesise_flow_def() {
            let s = CommonSettings {
                mxl_flow_id: FLOW_ID_A.to_owned(),
                name: "video-sender".to_owned(),
                caps: Some(video_caps()),
                ..settings(Side::Sender)
            };
            let out = super::synthesise_or_passthrough_mxl(
                &cat(),
                "nmossink",
                &s,
                &concrete_domain(),
                None,
            )
            .expect("Sender synthesis must succeed");
            let v = parse(&out.expect("Sender synthesis yields Some(json)"));
            assert_eq!(v["id"], FLOW_ID_A);
            assert_eq!(v["tags"]["urn:x-nvnmos:tag:name"][0], "video-sender");
        }

        /// When the user supplies a literal transport file, it is
        /// passed through verbatim regardless of side or whether
        /// `caps` is also set (caps cross-check happens further down).
        #[test]
        fn passthrough_wins_over_caps_synthesis() {
            let s = CommonSettings {
                mxl_flow_id: FLOW_ID_B.to_owned(),
                caps: Some(video_caps()),
                ..settings(Side::Receiver)
            };
            let resolved = Some(video_flow_def(FLOW_ID_A));
            let out = super::synthesise_or_passthrough_mxl(
                &cat(),
                "nmossrc",
                &s,
                &concrete_domain(),
                resolved.clone(),
            )
            .expect("passthrough must succeed");
            assert_eq!(
                out.as_deref(),
                resolved.as_deref(),
                "transport file must pass through unchanged when supplied"
            );
        }
    }
}
