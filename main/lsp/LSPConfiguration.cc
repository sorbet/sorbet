#include "main/lsp/LSPConfiguration.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "common/FileOps.h"
#include "main/lsp/LSPMessage.h"
#include "main/lsp/LSPOutput.h"
#include "main/lsp/json_types.h"
#include <filesystem>

using namespace std;

namespace sorbet::realmain::lsp {

namespace {
constexpr string_view sorbetScheme = "sorbet:"sv;
constexpr string_view httpsScheme = "https"sv;
} // namespace

namespace {

string getRootPath(LSPOutput &output, const options::Options &opts, spdlog::logger &logger) {
    if (opts.rawInputDirNames.empty() ||
        (opts.rawInputDirNames.size() > 1 && !opts.forciblySilenceLspMultipleDirError)) {
        string msg = opts.forciblySilenceLspMultipleDirError
                         ? "Sorbet's language server requires at least one input directory."
                         : "Sorbet's language server requires a single input directory.";
        msg += fmt::format(" However, {} are configured: [{}]", opts.rawInputDirNames.size(),
                           absl::StrJoin(opts.rawInputDirNames, ", "));
        logger.error(msg);
        auto params = make_unique<ShowMessageParams>(MessageType::Error, msg);
        output.write(make_unique<LSPMessage>(
            make_unique<NotificationMessage>("2.0", LSPMethod::WindowShowMessage, move(params))));
        throw EarlyReturnWithCode(1);
    }
    return opts.rawInputDirNames.at(0);
}

MarkupKind getPreferredMarkupKind(vector<MarkupKind> formats) {
    if (absl::c_contains(formats, MarkupKind::Markdown)) {
        return MarkupKind::Markdown;
    } else {
        return MarkupKind::Plaintext;
    }
}
} // namespace

LSPConfiguration::LSPConfiguration(const options::Options &opts, shared_ptr<LSPOutput> output,
                                   shared_ptr<spdlog::logger> logger, bool disableFastPath)
    : initialized(atomic<bool>(false)), opts(opts), output(move(output)), logger(move(logger)),
      disableFastPath(disableFastPath), rootPath(getRootPath(*this->output, opts, *this->logger)) {}

void LSPConfiguration::assertHasClientConfig() const {
    if (!clientConfig) {
        Exception::raise("clientConfig is not initialized.");
    }
}

core::TrackUntyped LSPClientConfiguration::parseEnableHighlightUntyped(const SorbetInitializationOptions &options,
                                                                       core::TrackUntyped defaultIfUnset) {
    if (!options.highlightUntyped.has_value()) {
        return defaultIfUnset;
    } else if (auto *enabled = get_if<bool>(&options.highlightUntyped.value())) {
        return *enabled ? core::TrackUntyped::Everywhere : core::TrackUntyped::Nowhere;
    } else {
        auto &highlightUntyped = get<string>(options.highlightUntyped.value());
        if (highlightUntyped == "" || highlightUntyped == "everywhere") {
            return core::TrackUntyped::Everywhere;
        } else if (highlightUntyped == "everywhere-but-tests") {
            return core::TrackUntyped::EverywhereButTests;
        } else {
            return core::TrackUntyped::Nowhere;
        }
    }
}

LSPClientConfiguration::LSPClientConfiguration(const InitializeParams &params) {
    // Note: Default values for fields are set in class definition.
    if (auto rootUriString = get_if<string>(&params.rootUri)) {
        if (absl::EndsWith(*rootUriString, "/")) {
            rootUri = rootUriString->substr(0, rootUriString->length() - 1);
        } else {
            rootUri = *rootUriString;
        }
    }

    if (params.capabilities->textDocument.has_value()) {
        auto &textDocument = params.capabilities->textDocument.value();
        if (textDocument->completion.has_value()) {
            auto &completion = textDocument->completion.value();
            if (completion->completionItem.has_value()) {
                auto &completionItem = completion->completionItem.value();
                clientCompletionItemSnippetSupport = completionItem->snippetSupport.value_or(false);
                if (completionItem->documentationFormat != nullopt) {
                    clientCompletionItemMarkupKind =
                        getPreferredMarkupKind(completionItem->documentationFormat.value());
                }
            }
        }
        if (textDocument->hover.has_value()) {
            auto &hover = textDocument->hover.value();
            if (hover->contentFormat.has_value()) {
                auto &contentFormat = hover->contentFormat.value();
                clientHoverMarkupKind = getPreferredMarkupKind(contentFormat);
            }
        }
        if (textDocument->codeAction.has_value()) {
            auto &codeAction = textDocument->codeAction.value();
            if (codeAction->dataSupport.has_value()) {
                clientCodeActionDataSupport = codeAction->dataSupport.value_or(false);
            }

            if (codeAction->resolveSupport.has_value()) {
                auto &properties = codeAction->resolveSupport.value()->properties;
                clientCodeActionResolveEditSupport =
                    absl::c_any_of(properties, [](auto prop) { return prop == "edit"; });
            }
        }
    }

    if (params.initializationOptions) {
        auto &initOptions = *params.initializationOptions;
        enableOperationNotifications = initOptions->supportsOperationNotifications.value_or(false);
        enableTypecheckInfo = initOptions->enableTypecheckInfo.value_or(false);
        enableSorbetURIs = initOptions->supportsSorbetURIs.value_or(false);
        initialEnableHighlightUntyped = parseEnableHighlightUntyped(*initOptions, core::TrackUntyped::Nowhere);
        enableTypedFalseCompletionNudges = initOptions->enableTypedFalseCompletionNudges.value_or(true);
        initialHighlightUntypedDiagnosticSeverity =
            initOptions->highlightUntypedDiagnosticSeverity.value_or(DiagnosticSeverity::Information);
    }
}

static string urlDecode(string_view uri) {
    vector<pair<const absl::string_view, string>> replacements;
    string to;

    for (size_t pos = uri.find('%'); pos != string::npos; pos = uri.find('%', pos + 1)) {
        // Capture the 3-character percent-encoded sequence starting at pos, e.g. "%3a"
        auto from = uri.substr(pos, 3);
        // add replacement only if % is actually followed by exactly 2 hex digits
        if (from.size() == 3 && isxdigit(static_cast<unsigned char>(from[1])) &&
            isxdigit(static_cast<unsigned char>(from[2]))) {
            to.clear();
            auto valid = absl::HexStringToBytes(from.substr(1), &to);
            ENFORCE(valid, "We checked it was valid above");
            replacements.push_back({from, to});
        }
    }

    return absl::StrReplaceAll(uri, replacements);
}

void LSPConfiguration::setClientConfig(shared_ptr<const LSPClientConfiguration> clientConfig) {
    if (this->clientConfig) {
        Exception::raise("Cannot call setClientConfig twice in one session!");
    }
    this->clientConfig = move(clientConfig);

    // Auto-derive the prefix from the relationship between rootUri and rootPath.
    // When the LSP client's workspace root is an ancestor of Sorbet's input directory
    // (e.g., editor opens /proj but Sorbet runs against /proj/Library/Homebrew),
    // file URIs need the intermediate path inserted. We detect this by comparing the
    // filesystem path implied by rootUri against the absolute form of rootPath.
    constexpr string_view fileScheme = "file://"sv;
    if (!absl::StartsWith(this->clientConfig->rootUri, fileScheme)) {
        return; // Non-file:// rootUri (e.g. remote Stripe setup): cannot derive prefix
    }
    // Decode percent-encoding (e.g. %20 → space) before comparing against the filesystem.
    // LSPClientConfiguration already strips trailing slashes from rootUri, so no extra
    // stripping is needed here for the URI side.
    string rootUriLocalPath = urlDecode(this->clientConfig->rootUri.substr(fileScheme.length()));

    // Resolve both paths through weakly_canonical so that symlinks (e.g. /var → /private/var
    // on macOS) don't cause a spurious mismatch between the two sides of the comparison.
    std::error_code ec;
    auto canonicalRootPath = std::filesystem::weakly_canonical(rootPath, ec).string();
    if (ec) {
        logger->debug("weakly_canonical(\"{}\") failed: {}; skipping sorbetRootPrefix derivation", rootPath,
                      ec.message());
        return;
    }
    auto canonicalRootUri = std::filesystem::weakly_canonical(rootUriLocalPath, ec).string();
    if (ec) {
        logger->debug("weakly_canonical(\"{}\") failed: {}; skipping sorbetRootPrefix derivation", rootUriLocalPath,
                      ec.message());
        return;
    }
    // Strip any trailing slashes that weakly_canonical may have left (e.g. for a root path "/")
    if (auto pos = canonicalRootPath.find_last_not_of('/'); pos != string::npos) {
        canonicalRootPath.resize(pos + 1);
    } else {
        canonicalRootPath.clear();
    }
    if (auto pos = canonicalRootUri.find_last_not_of('/'); pos != string::npos) {
        canonicalRootUri.resize(pos + 1);
    } else {
        canonicalRootUri.clear();
    }

    if (absl::StartsWith(canonicalRootPath, canonicalRootUri) &&
        canonicalRootPath.length() > canonicalRootUri.length() && canonicalRootPath[canonicalRootUri.length()] == '/') {
        // Store as slash-terminated so callers can unconditionally prepend it.
        sorbetRootPrefix = canonicalRootPath.substr(canonicalRootUri.length() + 1) + "/";
    }
}

string LSPConfiguration::localName2Remote(string_view filePath) const {
    ENFORCE(absl::StartsWith(filePath, rootPath));
    assertHasClientConfig();
    string_view relativeUri = filePath.substr(rootPath.length());
    // relativeUri is empty when filePath == rootPath (e.g. rootPath is ""); guard against
    // indexing into an empty string_view before stripping a leading slash.
    if (absl::StartsWith(relativeUri, "/")) {
        relativeUri = relativeUri.substr(1);
    }

    // Special case: Root uri is '' (happens in Monaco)
    if (clientConfig->rootUri.length() == 0) {
        return absl::StrCat(sorbetRootPrefix, relativeUri);
    }

    // Use a sorbet: URI if the file is not present on the client AND the client supports sorbet: URIs
    if (clientConfig->enableSorbetURIs &&
        FileOps::isFileIgnored(rootPath, filePath, opts.lspDirsMissingFromClient, {})) {
        return absl::StrCat(sorbetScheme, sorbetRootPrefix, relativeUri);
    }
    return absl::StrCat(clientConfig->rootUri, "/", sorbetRootPrefix, relativeUri);
}

string LSPConfiguration::remoteName2Local(string_view encodedUri) const {
    assertHasClientConfig();

    // VS Code URLencodes the file path, so we should decode first
    string uri = urlDecode(encodedUri);

    if (!isUriInWorkspace(uri) && !isSorbetUri(uri)) {
        logger->error(R"(msg="Unrecognized URI received from client" uri="{}")", absl::CEscape(uri));
        return string(uri);
    }

    const bool isSorbetURI = this->isSorbetUri(uri);
    const string_view root = isSorbetURI ? sorbetScheme : clientConfig->rootUri;
    string::iterator start = uri.begin() + root.length();
    if (*start == '/') {
        ++start;
    }

    string path = string(start, uri.end());

    const bool isHttps = isSorbetURI && absl::StartsWith(path, httpsScheme) && path.length() > httpsScheme.length() &&
                         path[httpsScheme.length()] == ':';
    if (isHttps) {
        return path;
    }

    // Strip the root path prefix: it fills the gap between rootUri/sorbetScheme and rootPath
    // in URI space, but is not part of Sorbet's internal file paths. This applies to both
    // file: and sorbet: URIs — localName2Remote inserts the prefix for both.
    if (absl::StartsWith(path, sorbetRootPrefix)) {
        path = path.substr(sorbetRootPrefix.length());
    }

    if (rootPath.length() > 0) {
        return absl::StrCat(rootPath, "/", path);
    } else {
        // Special case: Folder is '' (current directory)
        return path;
    }
}

core::FileRef LSPConfiguration::uri2FileRef(const core::GlobalState &gs, string_view uri) const {
    assertHasClientConfig();
    if (!isUriInWorkspace(uri) && !isSorbetUri(uri)) {
        return core::FileRef();
    }
    auto needle = remoteName2Local(uri);
    return gs.findFileByPath(needle);
}

string LSPConfiguration::fileRef2Uri(const core::GlobalState &gs, core::FileRef file) const {
    assertHasClientConfig();
    string uri;
    if (!file.exists()) {
        uri = "???";
    } else {
        auto &messageFile = file.data(gs);
        if (messageFile.isPayload()) {
            if (clientConfig->enableSorbetURIs) {
                uri = absl::StrCat(sorbetScheme, messageFile.path());
            } else {
                uri = string(messageFile.path());
            }
        } else {
            uri = localName2Remote(messageFile.path());
        }
    }
    return uri;
}

unique_ptr<Location> LSPConfiguration::loc2Location(const core::GlobalState &gs, core::Loc loc) const {
    assertHasClientConfig();
    auto range = Range::fromLoc(gs, loc);
    if (range == nullptr) {
        return nullptr;
    }
    string uri = fileRef2Uri(gs, loc.file());
    if (loc.file().exists() && loc.file().data(gs).isPayload() && !clientConfig->enableSorbetURIs) {
        // This is hacky because VSCode appends #4,3 (or whatever the position is of the
        // error) to the uri before it shows it in the UI since this is the format that
        // VSCode uses to denote which location to jump to. However, if you append #L4
        // to the end of the uri, this will work on github (it will ignore the #4,3)
        //
        // As an example, in VSCode, on hover you might see
        //
        // string.rbi(18,7): Method `+` has specified type of argument `arg0` as `String`
        //
        // When you click on the link, in the browser it appears as
        // https://git.corp.stripe.com/stripe-internal/ruby-typer/tree/master/rbi/core/string.rbi#L18%2318,7
        // but shows you the same thing as
        // https://git.corp.stripe.com/stripe-internal/ruby-typer/tree/master/rbi/core/string.rbi#L18
        uri = fmt::format("{}#L{}", uri, loc.toDetails(gs).first.line);
    }
    return make_unique<Location>(uri, std::move(range));
}

vector<string> LSPConfiguration::frefsToPaths(const core::GlobalState &gs, const vector<core::FileRef> &refs) const {
    vector<string> paths;
    paths.resize(refs.size());
    std::transform(refs.begin(), refs.end(), paths.begin(),
                   [&gs](const auto &ref) -> string { return string(ref.data(gs).path()); });
    return paths;
}

bool LSPConfiguration::isFileIgnored(string_view filePath) const {
    return FileOps::isFileIgnored(rootPath, filePath, opts.absoluteIgnorePatterns, opts.relativeIgnorePatterns);
}

bool LSPConfiguration::hasAllowedExtension(string_view filePath) const {
    return FileOps::hasAllowedExtension(filePath, this->opts.allowedExtensions);
}

bool LSPConfiguration::isSorbetUri(string_view uri) const {
    assertHasClientConfig();
    return clientConfig->enableSorbetURIs && absl::StartsWith(uri, sorbetScheme);
}

bool LSPConfiguration::isUriInWorkspace(string_view uri) const {
    assertHasClientConfig();
    return absl::StartsWith(uri, clientConfig->rootUri);
}

void LSPConfiguration::markInitialized() {
    initialized.store(true);
}

bool LSPConfiguration::isInitialized() const {
    return initialized.load();
}

const LSPClientConfiguration &LSPConfiguration::getClientConfig() const {
    assertHasClientConfig();
    return *clientConfig;
}

} // namespace sorbet::realmain::lsp
