#import "windows/MainWindowControllerPrivate.h"

#include "core/domain/request/request_defaults.hpp" // defaultPayloadFor (fresh-request factory)

@implementation MainWindowController (TypeRender)

#pragma mark Conditional render by type

// The current request's protocol. No model -> Http (harmless when no request is open).
- (core::RequestType)requestType {
    return _model ? _model->type() : core::RequestType::Http;
}

// The Kafka payload's client-kind (Producer/Consumer) — nil-safe (Http/... -> Producer, harmless default).
- (core::domain::KafkaClientKind)kafkaClientKind {
    if (!_model || _model->type() != core::domain::RequestType::Kafka) return core::domain::KafkaClientKind::Producer;
    return std::get<core::domain::KafkaRequest>(_model->payload()).kind();
}

// Toolbar Producer/Consumer toggle flipped: archive the OUTGOING kind's kafka-specific buffers + last
// response into _kafka{Producer,Consumer}{Req,Resp}Buffers (mirrors _bodyDrafts) and restore the INCOMING
// kind's archive if one exists, else fall back to a fresh default — a flip must never discard typed
// content. RequestType stays Kafka throughout (pure UI swap).
- (void)kafkaModeToggled:(id)sender {
    if (!_model || _model->type() != core::domain::RequestType::Kafka) return;
    using namespace core::domain;
    const auto &k = std::get<KafkaRequest>(_model->payload());
    bool wasProducer = (k.kind() == KafkaClientKind::Producer);

    // 1) Archive the OUTGOING kind's state. The trailing buffer is the SHARED per-request Config
    //    (timeout_ms/tls) tab — not per-kind — so it's carried over separately, never archived here.
    [self stashActiveReqBuffer];
    NSString *sharedConfigBuf = _reqBuffers.count ? _reqBuffers.lastObject : @"{}";
    NSArray<NSString *> *outgoingKafkaBufs =
        (_reqBuffers.count > 1) ? [_reqBuffers subarrayWithRange:NSMakeRange(0, _reqBuffers.count - 1)] : @[];
    if (wasProducer) {
        _kafkaProducerReqBuffers = outgoingKafkaBufs;
        _kafkaProducerRespBuffers = [_respBuffers copy];
        _kafkaProducerHasResp = _hasResp;
        _kafkaProducerLastResp = _lastResp;
    } else {
        _kafkaConsumerReqBuffers = outgoingKafkaBufs;
        _kafkaConsumerRespBuffers = [_respBuffers copy];
        _kafkaConsumerHasResp = _hasResp;
        _kafkaConsumerLastResp = _lastResp;
    }

    // 2) Resolve the INCOMING kind's kafka-specific buffers: the in-session archive if we have one, else
    //    the model's persisted inactiveDraft (how the other side survives app restart), else a fresh
    //    default — all serialized to JSON text so every path feeds the SAME parse step in (3).
    bool toConsumer = wasProducer;
    NSArray<NSString *> *incomingKafkaBufs = toConsumer ? _kafkaConsumerReqBuffers : _kafkaProducerReqBuffers;
    bool haveDraft = toConsumer ? (incomingKafkaBufs.count >= 1) : (incomingKafkaBufs.count >= 2);
    if (!haveDraft && k.inactiveDraft()) {
        // create()'s invariant: inactiveDraft holds the non-active alternative == the incoming kind.
        if (toConsumer) {
            const auto &c = std::get<KafkaConsumeSpec>(*k.inactiveDraft());
            incomingKafkaBufs = @[ N(core::serial::kafkaConsumeConfigToJson(c.config)) ];
        } else {
            const auto &p = std::get<KafkaProduceSpec>(*k.inactiveDraft());
            incomingKafkaBufs = @[ N(core::serial::kafkaMessageToJson(p.message)),
                                   N(core::serial::kafkaProduceConfigToJson(p.config)) ];
        }
        haveDraft = true;
    }
    if (!haveDraft) {
        if (toConsumer) {
            KafkaConsumeConfig cfg{{KafkaTopic::create("demo-topic").take()}, std::nullopt,
                                  ConsumerGroup::create("").take()};
            incomingKafkaBufs = @[ N(core::serial::kafkaConsumeConfigToJson(cfg)) ];
        } else {
            KafkaProduceConfig cfg{KafkaTopic::create("demo-topic").take()};
            KafkaMessage msg;
            msg.value = MessagePayload{"{}"};
            incomingKafkaBufs = @[ N(core::serial::kafkaMessageToJson(msg)), N(core::serial::kafkaProduceConfigToJson(cfg)) ];
        }
    }

    // 3) Parse those buffers into a domain Mode (same shapes syncModelFromEditors: parses) + rebuild _model.
    // KafkaRequest::Mode has no default alternative -> build the Result inline per branch.
    Result<KafkaRequest::Mode> mode = Result<KafkaRequest::Mode>::fail({ErrorCode::Internal, "", ""});
    if (toConsumer) {
        auto cfgR = core::serial::jsonToKafkaConsumeConfig(S(incomingKafkaBufs[0]));
        if (cfgR) mode = Result<KafkaRequest::Mode>::ok(KafkaRequest::Mode{KafkaConsumeSpec{cfgR.take()}});
    } else {
        auto msgR = core::serial::jsonToKafkaMessage(S(incomingKafkaBufs[0]));
        auto cfgR = core::serial::jsonToKafkaProduceConfig(S(incomingKafkaBufs[1]));
        if (msgR && cfgR) mode = Result<KafkaRequest::Mode>::ok(KafkaRequest::Mode{KafkaProduceSpec{cfgR.take(), msgR.take()}});
    }
    if (!mode.isOk()) return; // archived JSON somehow invalid -> leave the toggle/state untouched

    // The OUTGOING kind rides along as the model's inactiveDraft so it PERSISTS (autosave writes both
    // sides — the in-session buffer archive of step (1) dies with the window). Best effort: parse the
    // just-archived buffers (they may be newer than the model); unparseable mid-edit text falls back to
    // the model's last-synced state of that side.
    std::optional<KafkaRequest::Mode> outgoingDraft{k.mode()};
    if (wasProducer && outgoingKafkaBufs.count >= 2) {
        auto msgR = core::serial::jsonToKafkaMessage(S(outgoingKafkaBufs[0]));
        auto cfgR = core::serial::jsonToKafkaProduceConfig(S(outgoingKafkaBufs[1]));
        if (msgR && cfgR) outgoingDraft = KafkaRequest::Mode{KafkaProduceSpec{cfgR.take(), msgR.take()}};
    } else if (!wasProducer && outgoingKafkaBufs.count >= 1) {
        auto cfgR = core::serial::jsonToKafkaConsumeConfig(S(outgoingKafkaBufs[0]));
        if (cfgR) outgoingDraft = KafkaRequest::Mode{KafkaConsumeSpec{cfgR.take()}};
    }
    KafkaRequest::Mode incomingMode = mode.take();
    auto rebuilt = KafkaRequest::create(k.brokers(), k.security(), incomingMode, std::move(outgoingDraft));
    // A draft that fails create()'s invariants must not block the toggle itself — retry without it.
    if (!rebuilt) rebuilt = KafkaRequest::create(k.brokers(), k.security(), std::move(incomingMode));
    if (!rebuilt) return;
    _model = _model->withPayload(RequestModel::Payload(rebuilt.take()));

    // 4) Recompute tab titles/buttons for the new kind, then populate buffers directly — NOT via
    //    populateEditorsFromModel, which would wipe the drafts just archived in step (1).
    [self setRequestType:RequestType::Kafka];
    NSMutableArray<NSString *> *newReqBufs = [incomingKafkaBufs mutableCopy];
    [newReqBufs addObject:sharedConfigBuf];
    _reqBuffers = newReqBufs;
    NSInteger li = [self tabIndexForKey:_leftPaneActiveTabKey inTitles:_reqTabTitles];
    if (li >= (NSInteger)_reqBuffers.count) li = 0;
    _activeReqTab = li;
    _reqText.string = _reqBuffers.count ? _reqBuffers[li] : @"";
    [self highlightActiveTab:_reqTabButtons active:li];

    // Response pane: restore the incoming kind's cached result (or empty if it was never sent).
    _hasResp = toConsumer ? _kafkaConsumerHasResp : _kafkaProducerHasResp;
    _lastResp = toConsumer ? _kafkaConsumerLastResp : _kafkaProducerLastResp;
    [self applyResponseBuffers:(toConsumer ? _kafkaConsumerRespBuffers : _kafkaProducerRespBuffers) ?: @[]];
    [self updateStatus:@""];
    [self relayout];
}

- (void)mutateGrpc:(void (^)(core::domain::GrpcRequest::Parts &))fn {
    if (!_model || _model->type() != core::domain::RequestType::Grpc) return;
    const auto &g = std::get<core::domain::GrpcRequest>(_model->payload());
    core::domain::GrpcRequest::Parts p;
    p.target = g.target();
    p.service = g.service();
    p.method = g.method();
    p.methodType = g.methodType();
    p.message = g.message();
    p.metadata = g.metadata();
    p.protoSource = g.protoSource();
    p.tls = g.tls();
    fn(p);
    _model = _model->withPayload(core::domain::GrpcRequest::create(std::move(p)).take());
}

- (void)setRequestType:(core::domain::RequestType)t {
    // Ensure _model is of type t. Loading/import pass the model's current type -> no rebuild (keeps data);
    // the initial default + any real switch -> a fresh default payload of the new type.
    if (!_model || _model->type() != t) {
        core::domain::RequestId id = _model ? _model->id() : core::domain::RequestId("");
        std::string nm = _model ? _model->name() : std::string();
        int seq = _model ? _model->seq() : 0;
        // Keep the current request's config across a type switch; for a fresh editor (no model) take the
        // default per-request config from .env (not hardcoded). RequestConfig has no default ctor -> lambda.
        core::domain::RequestConfig cfg = [&]() -> core::domain::RequestConfig {
            if (_model) return _model->config();
            DeedConfig *dc = [DeedConfig shared];
            long long toMs = (long long)[dc intFor:@"DEFAULT_TIMEOUT_MS" def:core::kNewRequestTimeoutMsDefault];
            if (toMs <= 0) toMs = core::kNewRequestTimeoutMsDefault;
            return core::domain::RequestConfig{core::domain::Timeout::fromMillis(toMs).take(),
                                               (bool)[dc boolFor:@"VERIFY_TLS" def:YES]};
        }();
        _model = core::domain::RequestModel::create(id, nm, seq, cfg,
                                                    core::domain::defaultPayloadFor(t))
                     .take();
    }
    // Per-type tab sets come from the binder; Config is the LAST request tab for every type.
    RequestTypeUi *ui = TypeUiFor(t);
    _reqTabTitles = [ui requestTabTitles:*_model];
    _respTabTitles = [ui responseTabTitles:*_model];
    [self rebuildTabButtons];
}

- (void)rebuildTabButtons {
    for (OS9BevelButton *b in _reqTabButtons) [b removeFromSuperview];
    for (OS9BevelButton *b in _respTabButtons) [b removeFromSuperview];
    [_reqTabButtons removeAllObjects];
    [_respTabButtons removeAllObjects];
    if (_prettyButton) [_prettyButton removeFromSuperview];

    NSInteger i = 0;
    for (NSString *t in _reqTabTitles) {
        OS9BevelButton *b;
        if ([t isEqualToString:StrTabBody]) {
            // Body = format-picker dropdown (json/file/form), label "Body (MODE)".
            b = [[OS9BevelButton alloc] initWithTitle:[self bodyButtonTitle]
                                               target:self action:@selector(bodyButtonClicked:)];
            b.dropdown = YES;
        } else {
            b = [[OS9BevelButton alloc] initWithTitle:t target:self action:@selector(reqTabClicked:)];
        }
        b.tag = i++; [_reqTabButtons addObject:b]; [_mainPane addSubview:b];
    }
    i = 0;
    for (NSString *t in _respTabTitles) {
        OS9BevelButton *b = [[OS9BevelButton alloc] initWithTitle:t target:self action:@selector(respTabClicked:)];
        b.tag = i++; [_respTabButtons addObject:b]; [_mainPane addSubview:b];
    }
    _prettyButton = [[OS9BevelButton alloc] initWithTitle:[self prettyTitle]
                                                   target:self action:@selector(prettyToggle:)];
    _prettyButton.toolTip = StrTipPretty;
    [_mainPane addSubview:_prettyButton];
    _activeReqTab = 0;
    _activeRespTab = 0;
}

- (void)setHasRequest:(BOOL)has {
    _hasRequest = has;
    _reqText.editable = has;
    _sendButton.enabledState = has && !_sending;
    if (!has) {
        // Resign input context before clearing editor/URL contents (avoid dangling context).
        OS9SafeEndEditing(_window, _reqText);
        OS9SafeEndEditing(_window, _respText);
        _reqText.string = @""; _respText.string = @""; _urlField.stringValue = @""; _urlPrevLen = 0;
        _currentRel.clear(); _currentId.clear();
    }
    [self updateTitle];
}

@end
