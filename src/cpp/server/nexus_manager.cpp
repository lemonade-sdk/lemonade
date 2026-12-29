#include "lemon/nexus_manager.h"
#include "lemon/error_types.h"
#include "lemon/nexus_user_key.h"
#include "lemon/server/route_registry.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/network_beacon.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/string_utils.h"
#include "lemon/version.h"
#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>
#endif
#if defined(LEMONADE_ENABLE_NEXUS) && LEMONADE_ENABLE_NEXUS
#include <LemonadeNexusSDK/lemonade_nexus.h>
#endif
#include <curl/curl.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

namespace lemon {
namespace {
using json = nlohmann::json;
using namespace std::chrono_literals;
namespace field = nexus_access::field;
namespace query = nexus_access::query;
using utils::fill;
using nexus_access::kMeshServicePort;
using nexus_user_key::kMaxPort;
using nexus_access::kNexusPrefix;
constexpr const char* kLogTag = "Nexus";
constexpr const char* kSdkLogTag = "Nexus SDK";
constexpr const char* kJsonContentType = "application/json";
constexpr const char* kEventStreamContentType = "text/event-stream";
constexpr const char* kClientSessionHeader = "X-Client-Session-Id";
constexpr const char* kPeerNodeHeader = "X-Nexus-Peer-Node";
constexpr const char* kPeerKeyHeader = "X-Nexus-Peer-Key";
constexpr const char* kPeerPermissionsHeader = "X-Nexus-Peer-Permissions";
constexpr const char* kFamilyHeader = "X-Nexus-Family";
constexpr const char* kCatalogVersionHeader = "X-Nexus-Catalog-Version";
constexpr const char* kBridgeTokenHeaderName = "X-Nexus-Bridge-Token";
constexpr size_t kBridgeTokenBytes = 32;

std::string generate_bridge_token() {
    std::array<unsigned char, kBridgeTokenBytes> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("Failed to generate Nexus bridge token");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(bytes.size() * 2);
    for (unsigned char b : bytes) {
        token.push_back(kHex[b >> 4]);
        token.push_back(kHex[b & 0x0f]);
    }
    OPENSSL_cleanse(bytes.data(), bytes.size());
    return token;
}

json parse_peer_permissions(const std::string& names) {
    json permissions = json::array();
    size_t start = 0;
    while (start < names.size()) {
        const auto end = names.find(',', start);
        permissions.push_back(names.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return permissions;
}
constexpr int kDefaultServerPort = 9100;
constexpr size_t kMaxNameBytes = 128;
constexpr size_t kMaxHierarchyDepth = 128;
constexpr size_t kMaxNodeIdLength = 256;
constexpr size_t kAccountTagLength = 16;
constexpr size_t kMaxRequestBodyBytes = 64 * 1024;
constexpr size_t kMaxAvatarImageBytes = 128 * 1024;
constexpr size_t kAvatarRequestEnvelopeBytes = 2048;
// The largest integer a JavaScript client reads exactly.
constexpr uint64_t kMaxSafeInteger = 9007199254740991ULL;
constexpr const char* kPngDataUrlPrefix = "data:image/png;base64,";
constexpr size_t kLinkTokenLength = 68;
constexpr const char* kLinkTokenPrefix = "lnk_";
constexpr size_t kInviteCodeDigits = 8;
constexpr int kInviteTtlMinSeconds = 60;
constexpr int kInviteTtlMaxSeconds = 600;
constexpr size_t kMaxQueuedEvents = 128;
constexpr std::chrono::seconds kRetryDelayInitial = 5s;
constexpr std::chrono::seconds kRetryDelayMax = 60s;
constexpr std::chrono::seconds kSessionDropRetryDelay = 1s;
constexpr std::chrono::seconds kSupervisorPeriod = 5s;
constexpr std::chrono::minutes kIdleLockAfter = 5min;
constexpr time_t kMeshListenerReadTimeoutSeconds = 30;
constexpr time_t kMeshListenerWriteTimeoutSeconds = 300;
constexpr long kRelayStreamTimeoutSeconds = 300;
// WebAuthn authenticator data: the flags byte follows the 32-byte RP ID hash, and
// user presence (0x01) and user verification (0x04) must both be set.
constexpr size_t kAuthenticatorDataMinBytes = 37;
constexpr size_t kAuthenticatorFlagsOffset = 32;
constexpr unsigned char kUserPresentAndVerified = 0x05;
constexpr std::string_view kEd25519Prefix = "ed25519:";
constexpr std::string_view kNodeIdParameter = "{node_id}";
constexpr const char* kTreeNodeApi = "/api/tree/node/";
constexpr const char* kTreeChildrenApi = "/api/tree/children/";
constexpr const char* kAccountFile = "account.json";
constexpr const char* kIdentityFile = "identity.json";
constexpr const char* kServicePermissionPrefix = "svc:";
constexpr const char* kMsgPermissionList = "Send permissions as a list of names";
constexpr const char* kMsgUnlockFirst = "Unlock your network first";
constexpr const char* kMsgJoinFirst = "Join the network first";
constexpr const char* kMsgNotInGroup = "That device is not in your group";
constexpr const char* kMsgChooseAnotherMember = "Choose another member of your group";
constexpr const char* kMsgInvalidData = "The network returned invalid data";
const std::string kMsgDeviceName = "Enter a device name (up to " + std::to_string(kMaxNameBytes) + " characters)";
const std::string kMsgName = "Enter a name of up to " + std::to_string(kMaxNameBytes) + " characters";
const std::string kMsgGroupName = "Enter a group name (up to " + std::to_string(kMaxNameBytes) + " UTF-8 bytes)";
const std::string kMsgInviteCode = "Enter an " + std::to_string(kInviteCodeDigits) + "-digit code or a full invite token";
constexpr const char* kMsgAccountChanged = "The account changed. Sign in again.";
constexpr const char* kMsgOwnAccess = "You cannot change your own access";
constexpr const char* kMsgCreatorAdministers = "The group creator always administers the group";
constexpr const char* kMsgOnlyGroupAdmin = "Only a group admin can change member access";
constexpr const char* kMsgUnknownNetwork = "Unknown network operation";
constexpr const char* kMsgAvatarNotSaved = "Profile image could not be saved";
constexpr const char* kMsgChooseRole = "Choose the administrator, moderator or user role";
constexpr const char* kAuthorizationHeader = "Authorization";
constexpr const char* kBearerPrefix = "Bearer ";
constexpr const char* kContentTypeHeader = "Content-Type";
// HttpClient reports response header names in lower case.
constexpr const char* kResponseContentTypeKey = "content-type";
constexpr const char* kCacheControlHeader = "Cache-Control";
constexpr const char* kCacheControlNoStore = "no-store";
constexpr const char* kConnectionHeader = "Connection";
constexpr const char* kConnectionKeepAlive = "keep-alive";
constexpr const char* kAccelBufferingHeader = "X-Accel-Buffering";
constexpr const char* kAccelBufferingOff = "no";
constexpr const char* kOctetStreamContentType = "application/octet-stream";
constexpr const char* kMultipartContentTypePrefix = "multipart/form-data; boundary=";
constexpr const char* kRelayBoundaryPrefix = "lemonade-relay-";
constexpr const char* kBoundaryDashes = "--";
constexpr const char* kCrlf = "\r\n";
constexpr const char* kFormDataDisposition = "Content-Disposition: form-data; name=\"";
constexpr const char* kFormDataFilename = "\"; filename=\"";
constexpr const char* kSseIdField = "id: ";
constexpr const char* kSseEventField = "event: ";
constexpr const char* kSseDataField = "data: ";
constexpr const char* kSseErrorEvent = "error";
constexpr const char* kSseHeartbeat = ": heartbeat\n\n";
constexpr const char* kLoopbackAddress = "127.0.0.1";
constexpr const char* kLoopbackAddressV6 = "::1";
constexpr const char* kLoopbackAddressMapped = "::ffff:127.0.0.1";
constexpr const char* kLoopbackTcpServicePrefix = "tcp:127.0.0.1:";
constexpr const char* kNexusDataDir = "nexus";
constexpr const char* kRevokedKeyFile = "revoked-key.json";
constexpr const char* kPreferencesFile = "preferences.json";
constexpr const char* kTemporarySuffix = ".tmp";
constexpr const char* kJsonSuffix = ".json";
constexpr const char* kArchivedAccountPrefix = "account-";
constexpr const char* kArchivedUserAccountPrefix = "account-user-";
constexpr const char* kAvatarCacheDir = "avatar-cache";
constexpr const char* kCertsDir = "certs";
constexpr const char* kGroupLoopbackCertDir = "group-loopback";
constexpr const char* kUnknownValue = "unknown";
constexpr const char* kEnvDomain = "LEMONADE_NEXUS_DOMAIN";
constexpr const char* kEnvRegion = "LEMONADE_NEXUS_REGION";
constexpr const char* kEnvServer = "LEMONADE_NEXUS_SERVER";
constexpr const char* kEnvRpId = "LEMONADE_NEXUS_RP_ID";
constexpr const char* kEnvPort = "LEMONADE_NEXUS_PORT";
constexpr const char* kEnvGenesisPubkey = "LEMONADE_NEXUS_GENESIS_PUBKEY";
constexpr const char* kEnvStateDirectory = "STATE_DIRECTORY";
constexpr const char* kDefaultDomain = "lemonade-nexus.io";
// SEIP region label: the region's discovery records live under <region>.seip.<domain>.
constexpr const char* kDefaultRegion = "us-west";
constexpr const char* kSeipLabel = ".seip.";
constexpr const char* kDefaultDeviceName = "My Lemonade device";
constexpr std::string_view kLocalSuffix = ".local";
constexpr size_t kHostNameBufferBytes = 256;
constexpr const char* kTreeNodeCreateApi = "/api/tree/node";
constexpr const char* kTreeNodeUpdateApi = "/api/tree/node/update/";
constexpr const char* kTreeNodeDeleteApi = "/api/tree/node/delete/";
constexpr const char* kHomeGroupRole = "home";
constexpr const char* kAutoSelectionTarget = "auto";
constexpr const char* kDeleteConfirmation = "delete";
constexpr const char* kAccountDeletedStatus = "deleted";
constexpr const char* kIngressDeniedKind = "denied";
constexpr const char* kFlagOn = "1";
constexpr const char* kAppName = "lemonade";
constexpr const char* kRoutePolicyEnforced = "enforced";
constexpr const char* kRoutePolicyUnavailable = "unavailable";
// Catalog claim keys, as the SDK keys them: "path <url>" or "prefix <url>".
constexpr const char* kPathClaim = "path ";
constexpr const char* kPrefixClaim = "prefix ";
constexpr const char* kNodeIdPattern = "([A-Za-z0-9_-]+)";
constexpr const char* kRelayRoutePrefix = "peers/";
constexpr const char* kRelayTailPattern = "(/.*)";
constexpr const char* kHexDigits = "0123456789abcdef";
constexpr const char* kBase64UrlAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr const char* kBlank = " \t\r\n";
constexpr const char* kEllipsis = "...";
constexpr const char* kLogColumnMissing = "-";
constexpr size_t kLogColumnLimit = 256;
constexpr size_t kLogShortLimit = 32;
constexpr size_t kLogMethodLimit = 16;
constexpr size_t kLogPeerLimit = 128;
constexpr size_t kLogFamilyLimit = 64;
constexpr unsigned char kAsciiSpace = 0x20;
constexpr unsigned char kAsciiDelete = 0x7f;
// spdlog's numeric levels, as ln_set_log_callback delivers them.
constexpr int kSdkLogTrace = 0;
constexpr int kSdkLogDebug = 1;
constexpr int kSdkLogInfo = 2;
constexpr int kSdkLogWarn = 3;
// Texts of SDK and federation replies that lemond recognizes.
constexpr std::array<const char*, 2> kRateLimitedReplies = {"rate limited", "too many requests"};
// The C ABI reports every ln_auth_ed25519 failure as LN_ERR_AUTH, so the texts the SDK
// gives an unreachable federation on that path are recognized as well: its Tier 1
// directory found no server to verify, or the challenge never got an answer.
constexpr std::array<const char*, 3> kFederationUnreachableReasons = {"no verified Tier 1 server",
    "no server returned a verifiable authority chain", "challenge request failed"};
constexpr const char* kGenesisDiscoveryNeeds = "Genesis key discovery needs";
constexpr const char* kGenesisDiscoveryAgreeing = "agreeing servers";
// libcurl's texts for a connection that was refused, reset or closed before an answer;
// a timeout or an HTTP answer is not among them.
constexpr std::array<const char*, 6> kRelayRetryableReasons = {"Server returned nothing", "Couldn't connect", "Connection reset",
    "Recv failure", "Failure when receiving", "Empty reply"};
// The private API's refusal texts: "no <x> permission" and "... not found".
constexpr const char* kPrivateApiRefusalPrefix = "no ";
constexpr const char* kPrivateApiPermissionWord = "permission";
constexpr const char* kPrivateApiNotFound = "not found";
// The active mesh path of a peer, as `path` in ln_mesh_status peers.
enum class MeshPath { Relay, Lan, Direct };
std::optional<MeshPath> parse_mesh_path(std::string_view text) {
    if (text == "relay") return MeshPath::Relay;
    if (text == "lan") return MeshPath::Lan;
    if (text == "direct") return MeshPath::Direct;
    return std::nullopt;
}
constexpr const char* kLogSessionMoved = "Session moved: ";
constexpr const char* kLogDiscoveryTargetRefused = "The SDK refused the discovery target {} (SDK error {}); discovery uses the known servers only";
constexpr const char* kLogIdentityInUse = "Device identity in use: {} ({})";
constexpr const char* kLogStoreUnavailable = "{} (backend {})";
constexpr const char* kLogAccountArchived = "Archived the account of another identity as ";
constexpr const char* kLogKeyRevoked = "The network revoked device key {}; the account files are removed and a new key replaces it";
constexpr const char* kLogPasskeyReplaced = "Device key replaces the registered passkey of ";
constexpr const char* kLogInvitePresetReduced = "Invite grants the user preset without {}: this device does not hold them on the target group";
constexpr const char* kLogNetworkDevicesFailed = "Cannot list the network devices: ";
constexpr const char* kLogCatalogRegistered = "Registered route catalog version {} with {} families";
constexpr const char* kLogRelayFailed = "Relay to {} failed: {} {}: {}";
constexpr const char* kLogRelayRetry = "Relay to {} found no answer ({}); trying again in {} ms";
constexpr const char* kLogRelayNewBridge = "Relay to {} continues over a new mesh bridge";
constexpr const char* kLogBridgeReplaceFailed = "Cannot replace the mesh bridge to {}: {}";
constexpr const char* kLogSdkLogNotRouted = "Cannot route the Nexus SDK log to the server log; it stays on stdout";
constexpr const char* kLogNoCatalog = "Route policy is unavailable: no route catalog";
constexpr const char* kLogNoCatalogExport = "Route policy is unavailable: the Nexus SDK does not export ln_mesh_service_set_catalog";
constexpr const char* kLogMeshListenerUnbound = "Cannot bind the mesh listener; mesh peers cannot reach this server";
constexpr const char* kLogStartupRetry = "The mesh is enabled but cannot start: {}; next attempt in {} s";
constexpr const char* kLogRoutePolicy = "Nexus route policy: {} {} {} from {} (family {}, needs {}, catalog {})";
constexpr const char* kMsgMembershipUnverified = "Account membership could not be verified. Refresh the network and try again.";
constexpr const char* kMsgInvalidAvatarData = "The network returned invalid account image data";
constexpr const char* kMsgInvalidAvatarImage = "The network returned an invalid profile image";
constexpr const char* kMsgInvalidHierarchy = "Invalid group hierarchy";
constexpr const char* kMsgInvalidNode = "The network returned an invalid node";
constexpr const char* kMsgOnlyGroupsContain = "Only groups can contain other nodes";
constexpr const char* kMsgNodeOutsideGroup = "That node is outside your group or its hierarchy is too deep";
constexpr const char* kMsgInviteNoAdmin = "An invite cannot grant admin. Change the member's role after it joins.";
constexpr const char* kMsgInviteCannotGrant = "An invite cannot grant this permission: ";
constexpr const char* kMsgAdminByRole = "Change the member's role to grant or remove admin";
constexpr const char* kMsgUnknownPermission = "Unknown permission: ";
constexpr const char* kMsgOwnAdminAccess = "You cannot change your own admin access";
constexpr const char* kMsgDeviceNotJoined = "That device has not joined your group";
constexpr const char* kMsgPermissionUnknownToNetwork = "The network does not recognize that permission";
constexpr const char* kMsgInvalidMemberKey = "That member has an invalid device key";
constexpr const char* kMsgNodeGone = "That group or device no longer exists";
constexpr const char* kMsgChangeNotSaved = "The network could not save the change. Try again.";
constexpr const char* kMsgNetworkUnreachable = "Cannot reach the network. Try again.";
constexpr const char* kMsgChangeRefused = "The network refused the change: ";
constexpr const char* kMsgTransportNotStarted = "Could not start the mesh transport";
constexpr const char* kMsgDataplanePortBusy = "Could not bind the mesh dataplane to UDP port {}. Choose a free port, or 0 for any port.";
constexpr const char* kMsgCallerLacksService = "This Nexus caller lacks connection or service permission";
constexpr const char* kMsgAdminRequired = "Nexus administration requires an administrator";
constexpr const char* kMsgIdentityNotFromIngress = "Nexus identity must come from the mesh ingress";
constexpr const char* kMsgCallerIdentityRequired = "A verified Nexus caller identity is required";
constexpr const char* kMsgUnknownFamily = "Unknown Nexus service family";
constexpr const char* kMsgLocalControllerOnly = "Use the local controller for identity, lifecycle and relay operations";
constexpr const char* kMsgLocalManagementOnly = "Local network management only";
constexpr const char* kMsgRemoteRefused = "Connect through the authenticated Nexus mesh. Initial setup requires the local controller, SSH forwarding or a client on the local network.";
constexpr const char* kMsgRelayToSelf = "Use this device directly instead of relaying to it";
constexpr const char* kMsgNotLemonadeServer = "That device is not a Lemonade server";
constexpr const char* kMsgConnectNotAllowed = "This device is not allowed to connect to that device. Ask an admin to grant it Connect access.";
constexpr const char* kMsgDeviceOffline = "That device is offline or not reachable from this device";
constexpr const char* kMsgNoMeshAddress = "That device has no mesh address";
constexpr const char* kMsgStreamClosed = "The device's server closed the stream: ";
constexpr const char* kMsgNoAnswer = "no answer from the device";
constexpr const char* kMsgRelayTimeout = "That device's server did not answer within {} seconds";
constexpr const char* kMsgRelayUnreachable = "Cannot reach that device's server through the mesh";
constexpr const char* kMsgSdkRequestFailed = "Network request failed (SDK error {})";
constexpr const char* kMsgNetworkBusy = "The network is busy. Try again shortly.";
constexpr const char* kMsgGenesisDiscoveryHint = ". Check that the network's DNS names its servers and that this device reaches them over HTTPS, or set {} to the network's Genesis key.";
constexpr const char* kMsgEnvelopeMalformed = "The identity envelope is malformed";
constexpr const char* kMsgEnvelopeNotOpened = "The identity envelope does not open for the outstanding hand-off request, or the request expired";
constexpr const char* kMsgEnvelopeOpenFailed = "The identity envelope could not be opened (SDK error {})";
constexpr const char* kMsgAccountInvalid = "Device account is invalid; restore {}";
constexpr const char* kMsgInvalidServerPort = "Invalid Nexus server port";
constexpr const char* kMsgNoServerFound = "No network server found for {}{}";
constexpr const char* kMsgClientNotCreated = "Cannot create Nexus client";
constexpr const char* kMsgGenesisKeyEnvInvalid = "{} is not a base64 Ed25519 public key";
constexpr const char* kMsgSavedGenesisKeyInvalid = "Saved Genesis key is invalid; restore {}";
constexpr const char* kMsgIdentityUnreadable = "Cannot read the device identity";
constexpr const char* kMsgKeyRevokedUnlockAgain = "The network revoked that device key; create a new key and unlock again";
constexpr const char* kMsgIdentityNotLoaded = "Cannot load device identity";
constexpr const char* kMsgIdentityInvalid = "Device identity is invalid; restore {}";
constexpr const char* kMsgIdentityNotSaved = "Cannot save device identity";
constexpr const char* kMsgStoreUnavailable = "The device key store is not available: ";
constexpr const char* kMsgWaitingForUserKey = "Waiting for the signed-in user's device key. Unlock Nexus from the Lemonade tray.";
constexpr const char* kMsgNoIdentity = "This device has no identity yet";
constexpr const char* kMsgArchivedAccountInvalid = "Archived device account is invalid; restore ";
constexpr const char* kMsgAccountNotSaved = "Cannot save device account";
constexpr const char* kMsgAccountNotReplaced = "Cannot replace device account";
constexpr const char* kMsgKeyRevoked = "The network revoked this device's key: its account was deleted or the device was removed.";
constexpr const char* kMsgNewKeyFromTray = "Unlock Nexus from the Lemonade tray for a new device key, then join again.";
constexpr const char* kMsgNewKeyInUse = "A new device key is in use; join again with an invitation or create a network.";
constexpr const char* kMsgAccountNotOwned = "Account does not belong to this device identity";
constexpr const char* kMsgUnlocksWithPasskey = "This device unlocks with its passkey";
constexpr const char* kMsgNoPermissionForChange = "This device does not have permission for that change";
constexpr const char* kMsgInvalidMemberships = "The network returned invalid memberships";
constexpr const char* kMsgRoleOrPermissions = "Send a role or a list of permissions, not both";
constexpr const char* kMsgSendString = "Send {} as a string";
constexpr const char* kMsgSendEither = "Send {} or {}";
constexpr const char* kMsgInvalidChildren = "The network returned invalid children";
constexpr const char* kMsgInvalidHierarchyReply = "The network returned an invalid hierarchy";
constexpr const char* kMsgMeshConnectionFailed = "Cannot open a mesh connection to that device";
constexpr const char* kMsgHandoffNotStarted = "Cannot start an identity hand-off";
constexpr const char* kMsgNoHandoff = "No identity hand-off is outstanding. Request {} first.";
constexpr const char* kMsgNoCatalog = "lemond has no route catalog";
constexpr const char* kMsgCatalogRefused = "The SDK refused the route catalog (SDK error {})";
constexpr const char* kMsgMeshPortBusy = "Another program, such as the Lemonade Nexus app, already uses the mesh port";
constexpr const char* kMsgMeshPortFailed = "The mesh port could not start (SDK error {})";
constexpr const char* kMsgTargetForm = "Send target as \"local\", \"auto\", a node ID or null";
constexpr const char* kMsgAutoNoPeerKey = "Auto routing cannot carry a peer_key: select the device the key belongs to";
constexpr const char* kMsgMayNotConnect = "This device may not connect to that device";
constexpr const char* kMsgSelectionRejected = "The mesh port is not running, or that target cannot be selected";
constexpr const char* kMsgSelectionRefused = "The mesh port refused the selection";
constexpr const char* kMsgUnlockBeforeJoin = "Unlock this device before joining";
constexpr const char* kMsgNoIngressListener = "The mesh service listener is not running";
constexpr const char* kMsgJoinAsServerFailed = "Cannot join as a Lemonade server";
constexpr const char* kMsgCallerNotAdmin = "This Nexus caller does not administer the requested group";
constexpr const char* kMsgNoRpId = "The network did not report its passkey RP ID";
constexpr const char* kMsgPasskeyExists = "This device already has a passkey";
constexpr const char* kMsgUnlocksWithDeviceKey = "This device unlocks with its device key";
constexpr const char* kMsgChallengeFirst = "Request a registration challenge first";
constexpr const char* kMsgUseRegisteredPasskey = "Use this device's registered passkey";
constexpr const char* kMsgPasskeyVerification = "Passkey user verification is required";
constexpr const char* kMsgPasskeyMismatch = "Passkey does not match this device identity";
constexpr const char* kMsgNotRefounded = "This network was not founded again; use Leave network or Delete account instead";
constexpr const char* kMsgInviteCodeForGroup = "Enter the invite code for the group you are joining";
constexpr const char* kMsgAlreadyJoined = "This device already joined. Accept the invite to join another network.";
constexpr const char* kMsgOwnGroupNotLeft = "This device's own group cannot be left. Remove the device instead.";
constexpr const char* kMsgConfirmDeleteForm = "Send \"{}\": \"{}\" to delete this account permanently";
constexpr const char* kMsgAvatarUnsupported = "This mesh needs a Nexus server update to sync profile images.";
constexpr const char* kMsgAvatarUnavailable = "Cannot reach the account image service. Try again.";
constexpr const char* kMsgAvatarNotWritable = "You do not have permission to change this account image.";
constexpr const char* kMsgAvatarChanged = "The profile image changed. Refresh and try again.";
constexpr const char* kMsgAvatarRevisionLimit = "The account image revision limit was reached.";
constexpr const char* kMsgAvatarForm = "Expected a profile image or null";
constexpr const char* kMsgAvatarTooLargeForm = "Choose a PNG profile image under {} KiB.";
constexpr const char* kMsgMoveUnderSelf = "A node cannot move under itself";
constexpr const char* kMsgMoveIntoGroup = "Move a device or group into a group";
constexpr const char* kMsgNoAddPermission = "You do not have permission to add to that group";
constexpr const char* kMsgSelectGroup = "Select a group for this action";
constexpr const char* kMsgNoInvitePermission = "You do not have permission to invite members to this group";
constexpr const char* kMsgNoChangeGroupPermission = "You do not have permission to change this group";
constexpr const char* kMsgGroupNotSaved = "The network could not save the group";
constexpr const char* kMsgAdminWithAssignments = "Only an admin with access to this group's assignments can change permissions";
constexpr const char* kMsgChooseDevice = "Choose a device node";
constexpr const char* kMsgEgressFailed = "Remote server connection failed";
constexpr const char* kMsgNoRemovePermission = "This device does not have permission to remove that device";
constexpr const char* kMsgOnlyAdminDeviceAccess = "Only a group admin can change device access";
constexpr const char* kMsgAccessListHidden = "This device's access list is not visible to you. Ask the admin who invited it.";
constexpr const char* kMsgMemberAdministersDevice = "That member administers this device; change its role instead";
constexpr const char* kMsgOwnRole = "You cannot change your own role. Ask another admin.";
constexpr const char* kMsgOwnAccessAskAdmin = "You cannot change your own access. Ask another admin.";
constexpr const char* kMsgManagementListenerUnbound = "Cannot bind local network management listener";
constexpr const char* kMsgPreferencesNotSaved = "Cannot save Nexus preferences";
constexpr const char* kMsgShuttingDown = "Server is shutting down";
constexpr const char* kMsgEnableFirst = "Enable mesh first";
constexpr const char* kMsgInvalidFields = "Invalid request fields";
constexpr const char* kMsgBoundedJsonObject = "Expected a bounded JSON object";
constexpr const char* kMsgRoutePermissionsUnavailable = "Route permissions are unavailable on this server";
constexpr const char* kMsgTurnOnMesh = "Turn on the mesh first";
constexpr const char* kMsgRouteNoFamily = "Route '{}' has no valid route policy family";
constexpr const char* kMsgRouteClaimConflict = "Route '{}' claims {} for family '{}', which family '{}' already serves";
const std::string kMsgInviteLifetime = fill("Invite lifetime must be {} to {} seconds",
    {std::to_string(kInviteTtlMinSeconds), std::to_string(kInviteTtlMaxSeconds)});
const std::string kMsgUdpPort = fill("Enter a UDP port (1-{}), or 0 for any port", {std::to_string(kMaxPort)});
const std::string kMsgConfirmDelete = fill(kMsgConfirmDeleteForm, {field::confirm, kDeleteConfirmation});
const std::string kMsgAvatarTooLarge = fill(kMsgAvatarTooLargeForm, {std::to_string(kMaxAvatarImageBytes / 1024)});
// The federation's assignment refusals and lemond's answer for each, in match order.
enum class ReasonMatch { Contains, Prefix, Exact };
struct AssignmentRefusal {
    const char* reason;
    ReasonMatch match;
    int status;
    const char* message;
};
constexpr std::array<AssignmentRefusal, 8> kAssignmentRefusals = {{
    {"only an admin", ReasonMatch::Contains, 403, kMsgOnlyGroupAdmin},
    {"cannot change its own entry", ReasonMatch::Contains, 403, kMsgOwnAdminAccess},
    {"has not joined", ReasonMatch::Contains, 403, kMsgDeviceNotJoined},
    {"unknown permission", ReasonMatch::Prefix, 400, kMsgPermissionUnknownToNetwork},
    {"invalid principal", ReasonMatch::Exact, 400, kMsgInvalidMemberKey},
    {"node not found", ReasonMatch::Exact, 404, kMsgNodeGone},
    {"failed to persist node", ReasonMatch::Exact, 502, kMsgChangeNotSaved},
    {"server unreachable", ReasonMatch::Exact, 502, kMsgNetworkUnreachable}}};
using nexus_access::AvatarState;
using nexus_access::ConnectionType;
using nexus_access::EventType;
using nexus_access::HttpMethod;
using nexus_access::NodeType;
using nexus_access::Operation;
using nexus_access::Permission;
using nexus_access::Role;
using nexus_access::RouteFamily;
using nexus_access::SessionStatus;
using nexus_access::TreeKind;
using nexus_access::UnlockMethod;
bool local_address(const std::string& address) {
    return address == kLoopbackAddress || address == kLoopbackAddressV6 || address == kLoopbackAddressMapped;
}
// A client on the local network (RFC 1918) is a local operator for Nexus. The IPv6
// front reports an IPv4 client as an IPv4-mapped address, so that form is unwrapped first.
bool private_network_address(const std::string& address) {
    if (local_address(address)) return true;
    std::string ipv4 = address;
    if (address.find(':') != std::string::npos) {
        in6_addr mapped{};
        if (inet_pton(AF_INET6, address.c_str(), &mapped) != 1 || !IN6_IS_ADDR_V4MAPPED(&mapped)) return false;
        in_addr unwrapped{};
        std::memcpy(&unwrapped, &mapped.s6_addr[12], sizeof(unwrapped));
        char text[INET_ADDRSTRLEN] = {};
        if (!inet_ntop(AF_INET, &unwrapped, text, sizeof(text))) return false;
        ipv4 = text;
    }
    return NetworkBeacon::isRFC1918(ipv4);
}
class NexusError : public std::runtime_error {
public:
    NexusError(int status, const std::string& message, bool retryable = false)
        : std::runtime_error(message), status(status), retryable(retryable) {}
    int status;
    bool retryable;  // the federation was not reached; the same request may succeed later
    bool identity_revoked{false};  // the network revoked this device's key; no retry succeeds
};
std::string text(const json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : "";
}
bool flag(const json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_boolean() && it->get<bool>();
}
json string_list(const json& value) {
    json result = json::array();
    if (!value.is_array()) return result;
    for (const auto& item : value) {
        if (item.is_string() && std::find(result.begin(), result.end(), item) == result.end()) result.push_back(item);
    }
    return result;
}
bool contains(const json& list, const std::string& value) {
    return list.is_array() && std::find(list.begin(), list.end(), value) != list.end();
}
bool contains(const json& list, Permission permission) {
    return contains(list, std::string(nexus_access::name(permission)));
}
json ordered(const json& permissions) {
    json result = json::array();
    for (const auto permission : nexus_access::kPermissions) {
        if (contains(permissions, permission)) result.push_back(nexus_access::name(permission));
    }
    for (const auto& name : permissions) {
        if (!contains(result, name.get<std::string>())) result.push_back(name);
    }
    return result;
}
Role role_from(const std::string& text) {
    const auto role = nexus_access::parse_role(text);
    if (!role) throw NexusError(400, kMsgChooseRole);
    return *role;
}
json permissions_for(const json& assignments, const std::string& key) {
    if (!assignments.is_array()) return json::array();
    for (const auto& entry : assignments) {
        if (entry.is_object() && nexus_access::same_key(text(entry, field::management_pubkey), key)) {
            return string_list(entry.value(field::permissions, json::array()));
        }
    }
    return json::array();
}
json find_member(const json& members, const std::string& node_id) {
    for (const auto& member : members) {
        if (member.value(field::node_id, "") == node_id) return member;
    }
    return nullptr;
}
void disable_caching(httplib::Response& res) { res.set_header(kCacheControlHeader, kCacheControlNoStore); }
void reply_json(httplib::Response& res, int status, const json& body) {
    disable_caching(res);
    res.status = status;
    res.set_content(body.dump(), kJsonContentType);
}
void reply_error(httplib::Response& res, int status, const std::string& message) {
    reply_json(res, status, json{{field::error, message}});
}
std::string sse_frame(const json& event) {
    return kSseIdField + std::to_string(event.at(field::sequence).get<uint64_t>()) + '\n' + kSseEventField +
        event.at(field::type).get<std::string>() + '\n' + kSseDataField + event.dump() + "\n\n";
}

std::string multipart_body(const httplib::MultipartFormData& form, const std::string& boundary) {
    const std::string delimiter = kBoundaryDashes + boundary + kCrlf;
    std::string body;
    for (const auto& entry : form.fields) {
        body += delimiter + kFormDataDisposition + entry.second.name + '"' + kCrlf + kCrlf + entry.second.content + kCrlf;
    }
    for (const auto& entry : form.files) {
        const auto& file = entry.second;
        body += delimiter + kFormDataDisposition + file.name + kFormDataFilename + file.filename + '"' + kCrlf +
            kContentTypeHeader + ": " + (file.content_type.empty() ? kOctetStreamContentType : file.content_type) +
            kCrlf + kCrlf + file.content + kCrlf;
    }
    return body + kBoundaryDashes + boundary + kBoundaryDashes + kCrlf;
}

// Bridges a streamed peer reply to the client. The peer request runs on its own thread
// so the route handler learns the peer's status before httplib commits the response:
// a refusal before the first body byte keeps its status and JSON body, and a failure
// after that becomes one SSE error event.
class RelayStream {
public:
    ~RelayStream() { abandon(); }
    void start(const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers) {
        worker_ = std::thread([this, url, body, headers] { run(url, body, headers); });
    }
    int wait_for_status(std::string& reply, std::string& content_type) {
        std::unique_lock<std::mutex> lock(mutex_);
        ready_.wait(lock, [&] { return status_ != 0 || finished_; });
        if (success_locked() && !(finished_ && !forwarded_ && !failure_.empty())) {
            content_type = content_type_;
            return status_;
        }
        ready_.wait(lock, [&] { return finished_; });
        reply = error_body_;
        content_type = content_type_;
        // A 2xx whose transport broke before the first byte delivered nothing either.
        return success_locked() ? 0 : status_;
    }
    bool pull(httplib::DataSink& sink) {
        std::string next;
        std::string failure;
        bool finished = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [&] { return !chunk_.empty() || finished_; });
            next.swap(chunk_);
            finished = finished_;
            failure = failure_;
        }
        ready_.notify_all();
        if (!next.empty() && !sink.write(next.data(), next.size())) { disconnect(); return false; }
        if (!finished) return true;
        if (!failure.empty()) {
            auto payload = ErrorResponse::create(failure, ErrorType::BACKEND_ERROR);
            payload[field::error][field::status_code] = 502;
            const auto event = std::string(kSseEventField) + kSseErrorEvent + '\n' + kSseDataField + payload.dump() + "\n\n";
            sink.write(event.data(), event.size());
        }
        sink.done();
        return true;
    }
    void abandon() {
        disconnect();
        if (worker_.joinable()) worker_.join();
    }
    std::string failure() {
        std::lock_guard<std::mutex> lock(mutex_);
        return failure_;
    }

private:
    static constexpr size_t kMaxErrorBody = 64 * 1024;
    bool success_locked() const { return status_ >= 200 && status_ < 300; }
    void disconnect() {
        { std::lock_guard<std::mutex> lock(mutex_); client_gone_ = true; }
        ready_.notify_all();
    }
    bool client_gone() {
        std::lock_guard<std::mutex> lock(mutex_);
        return client_gone_;
    }
    void announce(int status, const std::map<std::string, std::string>& headers) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_ = status;
        const auto type = headers.find(kResponseContentTypeKey);
        if (type != headers.end()) content_type_ = type->second;
    }
    bool push(const char* data, size_t length) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!success_locked()) {
            if (error_body_.size() < kMaxErrorBody) error_body_.append(data, std::min(length, kMaxErrorBody - error_body_.size()));
            return true;
        }
        ready_.wait(lock, [&] { return chunk_.empty() || client_gone_; });
        if (client_gone_) return false;
        chunk_.assign(data, length);
        forwarded_ = true;
        ready_.notify_all();
        return true;
    }
    void run(const std::string& url, const std::string& body, const std::map<std::string, std::string>& headers) {
        std::map<std::string, std::string> response_headers;
        std::string failure;
        int status = 0;
        try {
            const auto result = utils::HttpClient::post_stream(url, body,
                [this](const char* data, size_t length) { return push(data, length); }, headers, kRelayStreamTimeoutSeconds,
                [this, &response_headers](int code) { announce(code, response_headers); },
                utils::HttpSecurityPolicy::TrustedLoopback, [this] { return client_gone(); }, &response_headers);
            status = result.status_code;
            if (result.curl_code != 0) failure = kMsgStreamClosed + result.curl_error;
        } catch (const std::exception& e) {
            failure = e.what();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // post_stream reports the status with the first body byte; a reply without a
            // body announces it only here.
            if (status_ == 0 && status != 0) {
                status_ = status;
                const auto type = response_headers.find(kResponseContentTypeKey);
                if (type != response_headers.end()) content_type_ = type->second;
            }
            if (!client_gone_) failure_ = failure;
            finished_ = true;
        }
        ready_.notify_all();
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::thread worker_;
    int status_{0};
    std::string content_type_;
    std::string chunk_;
    std::string error_body_;
    std::string failure_;
    bool forwarded_{false};
    bool finished_{false};
    bool client_gone_{false};
};
}

namespace nexus_access {
std::string_view name(Permission permission) {
    switch (permission) {
    case Permission::Read: return "read";
    case Permission::Write: return "write";
    case Permission::AddChild: return "add_child";
    case Permission::EditNode: return "edit_node";
    case Permission::DeleteNode: return "delete_node";
    case Permission::ExpandSubnet: return "expand_subnet";
    case Permission::ConnectPrivate: return "connect_private";
    case Permission::ConnectShared: return "connect_shared";
    case Permission::RelayForward: return "relay_forward";
    case Permission::RoutingCoordinate: return "routing_coordinate";
    case Permission::StunRespond: return "stun_respond";
    case Permission::RelayRegister: return "relay_register";
    case Permission::AllocateIp: return "allocate_ip";
    case Permission::Admin: return "admin";
    }
    return {};
}

std::optional<Permission> parse_permission(std::string_view text) {
    for (const auto permission : kPermissions) {
        if (name(permission) == text) return permission;
    }
    return std::nullopt;
}

std::string service_permission(RouteFamily family) {
    return std::string(kServicePermissionPrefix) + std::string(name(family));
}

bool service_permission(const std::string& name) {
    static const std::string prefix = kServicePermissionPrefix;
    return name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0 &&
        valid_route_family(name.substr(prefix.size()));
}

std::string_view name(Role role) {
    switch (role) {
    case Role::Administrator: return "admin";
    case Role::Moderator: return "moderator";
    case Role::User: return "user";
    }
    return {};
}

std::optional<Role> parse_role(std::string_view text) {
    if (text == "administrator" || text == "admin") return Role::Administrator;
    if (text == "moderator") return Role::Moderator;
    if (text == "user" || text == "member") return Role::User;
    return std::nullopt;
}

json role_permissions(Role role) {
    const auto preset = [](std::initializer_list<Permission> permissions, std::initializer_list<RouteFamily> families) {
        json names = json::array();
        for (const auto permission : permissions) names.push_back(name(permission));
        for (const auto family : families) names.push_back(service_permission(family));
        return ordered(names);
    };
    switch (role) {
    case Role::Administrator: {
        json names = json::array({name(Permission::Read), name(Permission::ConnectPrivate), name(Permission::Admin)});
        for (const auto family : kFamilies) names.push_back(service_permission(family));
        return ordered(names);
    }
    case Role::Moderator:
        return preset({Permission::Read, Permission::Write, Permission::AddChild, Permission::ConnectPrivate},
            {RouteFamily::Inference, RouteFamily::Mcp, RouteFamily::ModelsManage, RouteFamily::Jobs});
    case Role::User: break;
    }
    return preset({Permission::Read, Permission::ConnectPrivate}, {RouteFamily::Inference});
}

std::string_view name(NodeType type) {
    switch (type) {
    case NodeType::Root: return "root";
    case NodeType::Customer: return "customer";
    case NodeType::Endpoint: return "endpoint";
    }
    return {};
}

std::optional<NodeType> parse_node_type(std::string_view text) {
    for (const auto type : {NodeType::Root, NodeType::Customer, NodeType::Endpoint}) {
        if (name(type) == text) return type;
    }
    return std::nullopt;
}

std::string_view name(TreeKind kind) {
    switch (kind) {
    case TreeKind::Group: return "group";
    case TreeKind::Node: return "node";
    }
    return {};
}

std::optional<TreeKind> parse_tree_kind(std::string_view text) {
    for (const auto kind : {TreeKind::Group, TreeKind::Node}) {
        if (name(kind) == text) return kind;
    }
    return std::nullopt;
}

std::string_view name(UnlockMethod method) {
    switch (method) {
    case UnlockMethod::Passkey: return "passkey";
    case UnlockMethod::DeviceKey: return "device_key";
    }
    return {};
}

std::optional<UnlockMethod> parse_unlock_method(std::string_view text) {
    for (const auto method : {UnlockMethod::Passkey, UnlockMethod::DeviceKey}) {
        if (name(method) == text) return method;
    }
    return std::nullopt;
}

std::string_view name(ConnectionType type) {
    switch (type) {
    case ConnectionType::Local: return "local";
    case ConnectionType::P2p: return "p2p";
    case ConnectionType::Relay: return "relay";
    case ConnectionType::Unknown: return "unknown";
    }
    return {};
}

std::string_view name(AvatarState state) {
    switch (state) {
    case AvatarState::Ready: return "ready";
    case AvatarState::Unsupported: return "unsupported";
    case AvatarState::Unavailable: return "unavailable";
    }
    return {};
}

std::optional<AvatarState> parse_avatar_state(std::string_view text) {
    for (const auto state : {AvatarState::Ready, AvatarState::Unsupported, AvatarState::Unavailable}) {
        if (name(state) == text) return state;
    }
    return std::nullopt;
}

std::string_view name(SessionStatus status) {
    switch (status) {
    case SessionStatus::Disabled: return "disabled";
    case SessionStatus::Locked: return "locked";
    case SessionStatus::Ready: return "ready";
    case SessionStatus::Joining: return "joining";
    case SessionStatus::Running: return "running";
    case SessionStatus::Degraded: return "degraded";
    }
    return {};
}

std::string_view name(EventType type) {
    switch (type) {
    case EventType::LockChanged: return "nexus.lock_changed";
    case EventType::MeshChanged: return "nexus.mesh_changed";
    case EventType::MemberJoined: return "nexus.member_joined";
    case EventType::MemberLeft: return "nexus.member_left";
    }
    return {};
}

std::string_view name(HttpMethod method) {
    switch (method) {
    case HttpMethod::Get: return "GET";
    case HttpMethod::Post: return "POST";
    }
    return {};
}

namespace {
constexpr std::array<NexusRoute, 41> kNexusRouteTable = {{
    {HttpMethod::Get, "status", Operation::Status}, {HttpMethod::Get, "passkey/challenge", Operation::PasskeyChallenge},
    {HttpMethod::Get, "key/handoff", Operation::KeyHandoff}, {HttpMethod::Get, "devices", Operation::Devices},
    {HttpMethod::Get, "members", Operation::Members}, {HttpMethod::Get, "join/status", Operation::JoinStatus},
    {HttpMethod::Get, "events", Operation::Events}, {HttpMethod::Get, "tree", Operation::Tree}, {HttpMethod::Get, "account", Operation::Account},
    {HttpMethod::Get, "selection", Operation::Selection}, {HttpMethod::Get, "memberships", Operation::Memberships},
    {HttpMethod::Get, "route-permissions", Operation::RoutePermissions},
    {HttpMethod::Post, "enable", Operation::Enable}, {HttpMethod::Post, "disable", Operation::Disable},
    {HttpMethod::Post, "passkey/register", Operation::PasskeyRegister}, {HttpMethod::Post, "passkey/unlock", Operation::PasskeyUnlock},
    {HttpMethod::Post, "key/unlock", Operation::KeyUnlock}, {HttpMethod::Post, "invites", Operation::Invites},
    {HttpMethod::Post, "invites/cancel", Operation::InvitesCancel}, {HttpMethod::Post, "join", Operation::Join},
    {HttpMethod::Post, "egress", Operation::Egress}, {HttpMethod::Post, "lock", Operation::Lock}, {HttpMethod::Post, "device", Operation::Device},
    {HttpMethod::Post, "device/check", Operation::DeviceCheck}, {HttpMethod::Post, "account/avatar", Operation::AccountAvatar},
    {HttpMethod::Post, "selection", Operation::Selection}, {HttpMethod::Post, "invites/accept", Operation::InvitesAccept},
    {HttpMethod::Post, "account/delete", Operation::AccountDelete}, {HttpMethod::Post, "forget", Operation::Forget},
    {HttpMethod::Post, "devices/{node_id}/remove", Operation::DevicesRemove},
    {HttpMethod::Get, "devices/{node_id}/access", Operation::DevicesAccess},
    {HttpMethod::Post, "devices/{node_id}/access", Operation::DevicesAccess},
    {HttpMethod::Post, "members/{node_id}/role", Operation::MembersRole},
    {HttpMethod::Post, "members/{node_id}/permissions", Operation::MembersPermissions},
    {HttpMethod::Post, "memberships/{node_id}/leave", Operation::MembershipsLeave},
    {HttpMethod::Get, "tree/{node_id}/children", Operation::TreeChildren},
    {HttpMethod::Post, "tree/{node_id}/groups", Operation::TreeGroups}, {HttpMethod::Post, "tree/{node_id}/rename", Operation::TreeRename},
    {HttpMethod::Post, "tree/{node_id}/permissions", Operation::TreePermissions},
    {HttpMethod::Post, "tree/{node_id}/invites", Operation::TreeInvites}, {HttpMethod::Post, "tree/{node_id}/move", Operation::TreeMove}}};
}

const std::vector<NexusRoute>& nexus_routes() {
    static const std::vector<NexusRoute> routes(kNexusRouteTable.begin(), kNexusRouteTable.end());
    return routes;
}

bool same_key(const std::string& a, const std::string& b) {
    // The federation accepts either base64 spelling of a key, with or without the ed25519: prefix.
    const auto canonical = [](std::string key) {
        if (key.rfind(kEd25519Prefix, 0) == 0) key.erase(0, kEd25519Prefix.size());
        std::replace(key.begin(), key.end(), '-', '+');
        std::replace(key.begin(), key.end(), '_', '/');
        while (!key.empty() && key.back() == '=') key.pop_back();
        return key;
    };
    const auto left = canonical(a);
    return !left.empty() && left == canonical(b);
}

bool grants(const json& permissions, Permission permission) {
    return contains(permissions, permission) || contains(permissions, Permission::Admin);
}

bool grants(const json& permissions, const std::string& permission) {
    return contains(permissions, permission) || contains(permissions, Permission::Admin);
}

json account_summary(const json& members, const std::string& group_id,
                     const std::string& node_id, const std::string& identity_id) {
    const auto self = find_member(members, node_id);
    if (group_id.empty() || identity_id.empty() || self.is_null() || !self.value(field::permissions_known, false)) {
        throw NexusError(409, kMsgMembershipUnverified);
    }
    const auto permissions = self.value(field::permissions, json::array());
    const auto moderator = role_permissions(Role::Moderator);
    // Until Nexus stores named roles, only the complete preset identifies a moderator.
    const bool is_moderator = std::all_of(moderator.begin(), moderator.end(),
        [&](const json& permission) { return contains(permissions, permission.get<std::string>()); });
    const auto role = self.value(field::is_admin, false) ? Role::Administrator : is_moderator ? Role::Moderator : Role::User;
    return {{field::id, group_id}, {field::member_id, identity_id}, {field::device_node_id, node_id}, {field::role, name(role)}};
}

json account_avatar(const json& value, const std::string& group_id) {
    if (!value.is_object() || value.value(field::group_id, json()) != group_id ||
        !value.contains(field::revision) || !value[field::revision].is_number_integer() ||
        (!value[field::revision].is_number_unsigned() && value[field::revision].get<int64_t>() < 0) ||
        value[field::revision].get<uint64_t>() > kMaxSafeInteger ||
        !value.contains(field::image) || (!value[field::image].is_null() && !value[field::image].is_string()) ||
        !value.contains(field::can_write) || !value[field::can_write].is_boolean() ||
        (value.contains(field::pending) && (!value[field::pending].is_boolean() ||
            (value[field::pending].get<bool>() && !value[field::image].is_null())))) {
        throw NexusError(502, kMsgInvalidAvatarData);
    }
    if (value[field::image].is_string()) {
        const auto& image = value[field::image].get_ref<const std::string&>();
        if (image.size() > kMaxAvatarImageBytes || image.rfind(kPngDataUrlPrefix, 0) != 0) {
            throw NexusError(502, kMsgInvalidAvatarImage);
        }
    }
    return {{field::state, name(AvatarState::Ready)}, {field::revision, value[field::revision]},
        {field::image, value[field::image]}, {field::can_write, value[field::can_write]}, {field::pending, value.value(field::pending, false)}};
}

json tree_path(const std::string& id, const std::string& root_id,
               const std::function<json(const std::string&)>& fetch) {
    return tree_path(id, std::vector<std::string>{root_id}, fetch);
}

json tree_path(const std::string& id, const std::vector<std::string>& root_ids,
               const std::function<json(const std::string&)>& fetch) {
    json path = json::array();
    std::set<std::string> visited;
    auto current = id;
    while (!current.empty() && visited.size() < kMaxHierarchyDepth) {
        if (current.size() > kMaxNodeIdLength || current.find_first_not_of(kBase64UrlAlphabet) != std::string::npos || !visited.insert(current).second) {
            throw NexusError(400, kMsgInvalidHierarchy);
        }
        auto node = fetch(current);
        if (!node.is_object() || text(node, field::id) != current) throw NexusError(502, kMsgInvalidNode);
        const auto type = parse_node_type(text(node, field::type));
        if (!path.empty() && type != NodeType::Customer && type != NodeType::Root) {
            throw NexusError(400, kMsgOnlyGroupsContain);
        }
        path.push_back(node);
        if (std::find(root_ids.begin(), root_ids.end(), current) != root_ids.end()) return path;
        current = text(node, field::parent_id);
    }
    throw NexusError(403, kMsgNodeOutsideGroup);
}

json invite_permissions(const json& requested) {
    if (requested.is_null()) return nullptr;
    // The federation refuses any other tree name in an invite; svc: names pass through
    // and the federation reduces them to what the inviter holds.
    static constexpr std::array<Permission, 5> grantable = {Permission::Read, Permission::Write, Permission::AddChild,
        Permission::ConnectPrivate, Permission::ConnectShared};
    if (!requested.is_array() || requested.empty()) throw NexusError(400, kMsgPermissionList);
    json result = json::array();
    for (const auto& name : requested) {
        if (!name.is_string()) throw NexusError(400, kMsgPermissionList);
        const auto value = name.get<std::string>();
        const auto permission = parse_permission(value);
        if (permission == Permission::Admin) throw NexusError(400, kMsgInviteNoAdmin);
        if ((!permission || std::find(grantable.begin(), grantable.end(), *permission) == grantable.end()) && !service_permission(value)) {
            throw NexusError(400, kMsgInviteCannotGrant + value);
        }
        if (!contains(result, value)) result.push_back(value);
    }
    return ordered(result);
}

bool selection_key_allowed(const std::string& target, const std::string& peer_key) {
    return peer_key.empty() || target != kAutoSelectionTarget;
}

std::optional<bool> load_pin_request(bool mesh_peer, const json& pinned, RecipeOptions& options,
                                     std::set<std::string>& masked_saved_keys) {
    if (mesh_peer) {
        options.remove_option(field::pinned);
        masked_saved_keys.erase(field::pinned);
        return std::nullopt;
    }
    if (pinned.is_boolean()) return pinned.get<bool>();
    return std::nullopt;
}

const unsigned kCatalogRevision = 2;
namespace {
constexpr size_t kVersionPartDigits = 6;
constexpr uint64_t kVersionPartMax = 999;
constexpr uint64_t kVersionPartSpace = 1000;
constexpr uint64_t kCatalogRevisionSpace = 100;
}

uint64_t catalog_version(const std::string& lemond_version) {
    uint64_t parts[3] = {0, 0, 0};
    size_t pos = 0;
    for (auto& part : parts) {
        const auto start = pos;
        while (pos < lemond_version.size() && lemond_version[pos] >= '0' && lemond_version[pos] <= '9' && pos - start < kVersionPartDigits) {
            part = part * 10 + static_cast<uint64_t>(lemond_version[pos] - '0');
            ++pos;
        }
        if (pos == start) return 0;
        if (&part != &parts[2]) {
            if (pos >= lemond_version.size() || lemond_version[pos] != '.') return 0;
            ++pos;
        }
    }
    if (parts[1] > kVersionPartMax || parts[2] > kVersionPartMax) return 0;
    return ((parts[0] * kVersionPartSpace + parts[1]) * kVersionPartSpace + parts[2]) * kCatalogRevisionSpace + kCatalogRevision;
}

namespace {
struct CatalogClaim {
    bool exact;
    std::string url;
    std::string raw;
};
void for_each_catalog_claim(const nlohmann::ordered_json& routes,
                            const std::function<void(const std::string&, const std::string&, const std::string&, const CatalogClaim&)>& visit) {
    for (const auto& route : routes) {
        const auto id = route.value(field::id, std::string());
        const auto family = route.value(field::family, std::string());
        if (!valid_route_family(family)) throw std::logic_error(fill(kMsgRouteNoFamily, {id}));
        const auto prefixes = parse_prefixes(route.value(field::prefixes, std::string())).value_or(Prefixes::Root);
        for (const auto& path_item : route.at(field::paths)) {
            for (const auto& url : prefixed_paths(prefixes, path_item.get<std::string>())) {
                CatalogClaim claim;
                claim.raw = url;
                const auto parameter = url.find('{');
                claim.exact = parameter == std::string::npos;
                claim.url = claim.exact ? url : url.substr(0, parameter);
                while (claim.exact && claim.url.size() > 1 && claim.url.back() == '/') claim.url.pop_back();
                for (const auto& method : route.at(field::methods)) visit(family, id, method.get<std::string>(), claim);
            }
        }
    }
}
}

nlohmann::ordered_json service_catalog(const nlohmann::ordered_json& routes, const std::string& lemond_version) {
    // The SDK refuses a catalog that lists one method and URL twice, even within a
    // family, so every claim appears once.
    std::set<std::string> prefixes;  // "family METHOD prefix"
    for_each_catalog_claim(routes, [&](const std::string& family, const std::string&, const std::string& method, const CatalogClaim& claim) {
        if (!claim.exact) prefixes.insert(family + " " + method + " " + claim.url);
    });
    nlohmann::ordered_json families = nlohmann::ordered_json::array();
    std::map<std::string, std::string> claims;  // "METHOD path|prefix url", as the SDK keys them -> family
    std::string current_family;
    std::string current_key;
    nlohmann::ordered_json current_methods = nlohmann::ordered_json::array();
    const auto family_routes = [&](const std::string& family) -> nlohmann::ordered_json& {
        for (auto& item : families) {
            if (item.at(field::name) == family) return item[field::routes];
        }
        families.push_back({{field::name, family}, {field::routes, nlohmann::ordered_json::array()}});
        return families.back()[field::routes];
    };
    const auto flush = [&] {
        if (!current_methods.empty()) {
            family_routes(current_family).push_back({{field::methods, current_methods},
                {current_key.rfind(kPathClaim, 0) == 0 ? field::path : field::prefix, current_key.substr(current_key.find(' ') + 1)}});
        }
        current_methods = nlohmann::ordered_json::array();
    };
    for_each_catalog_claim(routes, [&](const std::string& family, const std::string& id, const std::string& method, const CatalogClaim& claim) {
        family_routes(family);
        const std::string kind_and_url = (claim.exact ? kPathClaim : kPrefixClaim) + claim.url;
        if (current_family != family || current_key != kind_and_url) {
            flush();
            current_family = family;
            current_key = kind_and_url;
        }
        const auto key = method + " " + kind_and_url;
        const auto owner = claims.emplace(key, family);
        if (!owner.second && owner.first->second != family) {
            throw std::logic_error(fill(kMsgRouteClaimConflict, {id, key, family, owner.first->second}));
        }
        if (!owner.second) return;
        if (claim.exact && prefixes.count(family + " " + method + " " + claim.raw)) return;
        current_methods.push_back(method);
    });
    flush();
    family_routes(std::string(name(RouteFamily::Management))).push_back({{field::methods, {name(HttpMethod::Get), name(HttpMethod::Post)}}, {field::prefix, kNexusPrefix}});
    return {{field::version, catalog_version(lemond_version)},
        {field::app, {{field::name, kAppName}, {field::version, lemond_version}}},
        {field::families, families}};
}

std::string ingress_denied_log_line(const json& event) {
    const auto column = [&](const char* key, size_t limit = kLogColumnLimit) {
        std::string value;
        const auto it = event.is_object() ? event.find(key) : event.end();
        if (it == event.end()) return std::string(kLogColumnMissing);
        if (it->is_string()) value = it->get<std::string>();
        else if (it->is_number_unsigned()) value = std::to_string(it->get<uint64_t>());
        else if (it->is_number_integer()) value = std::to_string(it->get<int64_t>());
        else if (it->is_array()) {
            for (const auto& item : *it) {
                if (!item.is_string()) continue;
                if (!value.empty()) value += ',';
                value += item.get<std::string>();
            }
        }
        if (value.size() > limit) value = value.substr(0, limit) + kEllipsis;
        for (auto& c : value) {
            if (static_cast<unsigned char>(c) < kAsciiSpace || c == kAsciiDelete) c = '?';
        }
        return value.empty() ? std::string(kLogColumnMissing) : value;
    };
    return fill(kLogRoutePolicy, {column(field::kind, kLogShortLimit), column(field::method, kLogMethodLimit), column(field::path),
        column(field::peer_node_id, kLogPeerLimit), column(field::family, kLogFamilyLimit), column(field::required),
        column(field::catalog_version, kLogShortLimit)});
}

const char* const kBridgeTokenHeader = kBridgeTokenHeaderName;
const std::vector<std::string> kPeerHeaders = {kPeerNodeHeader, kPeerKeyHeader, kPeerPermissionsHeader, kFamilyHeader,
    kCatalogVersionHeader, kBridgeTokenHeaderName};

namespace {
thread_local PeerContext g_request_peer;
}

void accept_peer_headers(httplib::Request& req, bool mesh_ingress) {
    g_request_peer = PeerContext{};
    if (mesh_ingress) return;
    for (const auto& name : kPeerHeaders) req.headers.erase(name);
}

void set_request_peer(const httplib::Request& req) {
    g_request_peer = PeerContext{};
    g_request_peer.node_id = req.get_header_value(kPeerNodeHeader);
    g_request_peer.family = parse_family(req.get_header_value(kFamilyHeader));
    g_request_peer.permissions = parse_peer_permissions(req.get_header_value(kPeerPermissionsHeader));
}

const PeerContext& request_peer() {
    return g_request_peer;
}
bool request_from_mesh_peer() { return !request_peer().node_id.empty(); }

bool invite_code(const std::string& code) {
    const std::string_view prefix = kLinkTokenPrefix;
    const bool full_token = code.size() == kLinkTokenLength && code.rfind(prefix, 0) == 0 &&
        code.substr(prefix.size()).find_first_not_of(kHexDigits) == std::string::npos;
    return full_token || (code.size() == kInviteCodeDigits && code.find_first_not_of(nexus_access::kDecimalDigits) == std::string::npos);
}

json tree_entry(const json& node, const std::string& self_key, bool ancestor_admin) {
    const auto type = parse_node_type(text(node, field::type));
    const bool group = type == NodeType::Customer || type == NodeType::Root;
    const auto assignments = node.value(field::assignments, json::array());
    const auto permissions = permissions_for(assignments, self_key);
    const bool admin = ancestor_admin || contains(permissions, Permission::Admin);
    const bool access_known = grants(permissions, Permission::EditNode);
    return {{field::id, text(node, field::id)}, {field::parent_id, text(node, field::parent_id)},
        {field::name, text(node, field::hostname)}, {field::kind, name(group ? TreeKind::Group : TreeKind::Node)},
        {field::node_type, text(node, field::type)}, {field::tunnel_ip, text(node, field::tunnel_ip)},
        {field::is_inference, flag(node, field::is_inference)}, {field::management_pubkey, text(node, field::mgmt_pubkey)},
        {field::permissions, permissions}, {field::can_add_group, group && (admin || grants(permissions, Permission::AddChild))},
        {field::can_rename, group && (admin || grants(permissions, Permission::EditNode))},
        {field::can_manage, group && admin && access_known}, {field::access_known, access_known}, {field::is_admin, admin},
        {field::assignments, access_known ? assignments : json::array()}};
}

json merge_members(const json& group, const json& children, const json& peers,
                   const std::string& self_key, const std::string& self_node_id, const json& mesh_peers,
                   const json& network) {
    const auto group_acl = group.value(field::assignments, json::array());
    // The federation returns a node's full assignment list only to callers with edit_node on it.
    const bool group_acl_known = grants(permissions_for(group_acl, self_key), Permission::EditNode);
    const auto creator = text(group, field::mgmt_pubkey);
    const auto network_entry = [&](const std::string& id) {
        if (network.is_array()) {
            for (const auto& device : network) {
                if (device.is_object() && text(device, field::node_id) == id) return device;
            }
        }
        return json::object();
    };
    const auto peer_entry = [&](const std::string& id) {
        if (peers.is_array()) {
            for (const auto& candidate : peers) {
                if (candidate.is_object() && text(candidate, field::node_id) == id) return candidate;
            }
        }
        return json::object();
    };
    const auto connection_type = [&](const std::string& id, bool self, const json& peer) {
        auto type = self ? ConnectionType::Local : ConnectionType::Unknown;
        // Discovery endpoints are candidates; only the dataplane knows the active path.
        if (!self && flag(peer, field::is_online) && mesh_peers.is_array()) {
            for (const auto& connection : mesh_peers) {
                if (!connection.is_object() || text(connection, field::node_id) != id || !flag(connection, field::is_online)) continue;
                if (connection.value(field::last_rx, int64_t{0}) > 0 || connection.value(field::last_handshake, int64_t{0}) > 0) {
                    if (connection.contains(field::path)) {
                        const auto path = parse_mesh_path(text(connection, field::path));
                        if (path == MeshPath::Relay) type = ConnectionType::Relay;
                        else if (path == MeshPath::Lan || path == MeshPath::Direct) type = ConnectionType::P2p;
                    } else if (!text(connection, field::relay_endpoint).empty()) type = ConnectionType::Relay;
                    else if (!text(connection, field::endpoint).empty()) type = ConnectionType::P2p;
                }
                break;
            }
        }
        return name(type);
    };
    const auto latency = [](const json& peer) {
        return peer.contains(field::latency_ms) && peer[field::latency_ms].is_number() ? peer[field::latency_ms].get<double>() : 0.0;
    };
    json members = json::array();
    if (!children.is_array()) return members;
    std::set<std::string> listed;
    for (const auto& child : children) {
        if (!child.is_object() || parse_node_type(text(child, field::type)) != NodeType::Endpoint) continue;
        const auto id = text(child, field::id);
        if (id.empty()) continue;
        listed.insert(id);
        const auto key = text(child, field::mgmt_pubkey);
        const bool self = id == self_node_id;
        const bool permissions_known = group_acl_known || self;
        const auto permissions = permissions_known ? permissions_for(group_acl, key) : json::array();
        const bool owner = same_key(key, creator);
        const auto device_acl = child.value(field::assignments, json::array());
        const auto own_device = permissions_for(device_acl, self_key);
        const bool access_known = grants(own_device, Permission::EditNode);
        json access = json::array();
        if (access_known && device_acl.is_array()) {
            for (const auto& entry : device_acl) {
                if (!entry.is_object()) continue;
                access.push_back({{field::management_pubkey, text(entry, field::management_pubkey)},
                    {field::permissions, string_list(entry.value(field::permissions, json::array()))}});
            }
        }
        const auto peer = peer_entry(id);
        const auto listed_device = network_entry(id);
        members.push_back({{field::node_id, id}, {field::device_name, text(child, field::hostname)},
            {field::tunnel_ip, text(child, field::tunnel_ip)}, {field::management_pubkey, key},
            {field::permissions, ordered(permissions)}, {field::permissions_known, permissions_known},
            {field::is_admin, permissions_known ? contains(permissions, Permission::Admin) : owner}, {field::is_owner, owner},
            {field::is_inference, flag(child, field::is_inference)},
            {field::access, access}, {field::access_known, access_known},
            {field::can_remove, !self && grants(own_device, Permission::DeleteNode)},
            {field::is_online, self || flag(peer, field::is_online)},
            {field::connection_type, connection_type(id, self, peer)},
            {field::latency_ms, latency(peer)},
            {field::member, false}, {field::group_role, kHomeGroupRole},
            {field::can_connect, self || flag(listed_device, field::can_connect)}, {field::can_connect_known, self || network.is_array()}});
    }
    // Devices outside this group's children: members that joined it from their own
    // networks, and the devices of networks this identity joined. Their permissions and
    // device access belong to other groups, so they are not reported here.
    if (network.is_array()) {
        for (const auto& device : network) {
            if (!device.is_object()) continue;
            const auto id = text(device, field::node_id);
            if (id.empty() || id == self_node_id || !listed.insert(id).second) continue;
            const auto peer = peer_entry(id);
            const auto role = text(device, field::group_role);
            members.push_back({{field::node_id, id}, {field::device_name, text(device, field::device_name)},
                {field::tunnel_ip, text(device, field::tunnel_ip)}, {field::management_pubkey, text(device, field::mgmt_pubkey)},
                {field::permissions, json::array()}, {field::permissions_known, false},
                {field::is_admin, flag(device, field::admin)}, {field::is_owner, false},
                {field::is_inference, flag(device, field::is_inference)},
                {field::access, json::array()}, {field::access_known, false},
                {field::can_remove, false},
                {field::is_online, flag(peer, field::is_online)},
                {field::connection_type, connection_type(id, false, peer)},
                {field::latency_ms, latency(peer)},
                {field::member, flag(device, field::member)}, {field::group_role, role.empty() ? kHomeGroupRole : role},
                {field::group_id, text(device, field::group_id)},
                {field::can_connect, flag(device, field::can_connect)}, {field::can_connect_known, true}});
        }
    }
    return members;
}

json device_access(const json& members, const std::string& device_id, const std::string& self_node_id) {
    const auto target = find_member(members, device_id);
    if (target.is_null()) return nullptr;
    const auto self = find_member(members, self_node_id);
    const bool can_manage = self.is_object() && self.value(field::is_admin, false);
    const bool access_known = target.value(field::access_known, false);
    json rows = json::array();
    for (const auto& member : members) {
        const auto id = member.value(field::node_id, "");
        if (id == device_id || id == self_node_id) continue;
        const auto permissions = permissions_for(target.value(field::access, json::array()), member.value(field::management_pubkey, ""));
        rows.push_back({{field::node_id, id}, {field::device_name, member.value(field::device_name, "")},
            {field::is_admin, member.value(field::is_admin, false)},
            {field::see, grants(permissions, Permission::Read)}, {field::connect, grants(permissions, Permission::ConnectPrivate)},
            {field::editable, can_manage && access_known && !contains(permissions, Permission::Admin)}});
    }
    return {{field::node_id, device_id}, {field::device_name, target.value(field::device_name, "")},
        {field::access_known, access_known}, {field::can_manage, can_manage}, {field::members, rows}};
}

json group_permissions(const json& requested, bool admin) {
    if (!requested.is_array()) throw NexusError(400, kMsgPermissionList);
    json result = json::array({name(Permission::Read)});
    for (const auto& item : requested) {
        if (!item.is_string()) throw NexusError(400, kMsgPermissionList);
        const auto value = item.get<std::string>();
        const auto permission = parse_permission(value);
        if (permission == Permission::Admin) throw NexusError(400, kMsgAdminByRole);
        if (!permission && !service_permission(value)) throw NexusError(400, kMsgUnknownPermission + value);
        if (!contains(result, value)) result.push_back(value);
    }
    if (admin) result.push_back(name(Permission::Admin));
    return ordered(result);
}

json device_permissions(const json& current, bool see, bool connect) {
    json result = json::array();
    for (const auto& item : string_list(current)) {
        const auto permission = parse_permission(item.get<std::string>());
        if (permission != Permission::Read && permission != Permission::ConnectPrivate) result.push_back(item);
    }
    if (see || connect) result.push_back(name(Permission::Read));
    if (connect) result.push_back(name(Permission::ConnectPrivate));
    return ordered(result);
}

std::pair<int, std::string> assignment_error(const std::string& reason) {
    if (reason.empty()) return {502, kMsgNetworkUnreachable};
    for (const auto& refusal : kAssignmentRefusals) {
        const bool matched = refusal.match == ReasonMatch::Contains ? reason.find(refusal.reason) != std::string::npos :
            refusal.match == ReasonMatch::Prefix ? reason.rfind(refusal.reason, 0) == 0 : reason == refusal.reason;
        if (matched) return {refusal.status, refusal.message};
    }
    return {502, kMsgChangeRefused + reason};
}

uint64_t newer_tier1_epoch(const json& membership, uint64_t saved) {
    if (!membership.is_object()) return 0;
    const auto epoch = membership.find(field::epoch);
    if (epoch == membership.end() || !epoch->is_number_integer() ||
        (!epoch->is_number_unsigned() && epoch->get<int64_t>() < 0)) return 0;
    const auto value = epoch->get<uint64_t>();
    return value > saved ? value : 0;
}

bool session_dropped(const json& mesh_status) {
    return mesh_status.is_object() && mesh_status.value(field::needs_rejoin, false);
}

IdentitySource identity_source(const ProcessRole& role) {
    switch (role.os) {
    case ProcessRole::Os::Windows: return IdentitySource::User;
    case ProcessRole::Os::MacOS: return role.root ? IdentitySource::Handoff : IdentitySource::User;
    case ProcessRole::Os::Linux: break;
    }
    return role.root || role.state_directory ? IdentitySource::System : IdentitySource::User;
}

ProcessRole current_process_role() {
    ProcessRole role{};
#ifdef _WIN32
    role.os = ProcessRole::Os::Windows;
#else
#ifdef __APPLE__
    role.os = ProcessRole::Os::MacOS;
#else
    role.os = ProcessRole::Os::Linux;
#endif
    role.root = geteuid() == 0;
#endif
    role.state_directory = !utils::get_environment_variable_utf8(kEnvStateDirectory).empty();
    return role;
}

const char* identity_source_name(IdentitySource source) {
    switch (source) {
    case IdentitySource::System: return "system";
    case IdentitySource::User: return "user";
    case IdentitySource::Handoff: return "handoff";
    }
    return "system";
}

std::string archived_account_file(const std::string& pubkey) {
    return kArchivedAccountPrefix + account_file_tag(pubkey) + kJsonSuffix;
}

std::string account_file_tag(const std::string& pubkey) {
    auto key = pubkey;
    if (key.rfind(kEd25519Prefix, 0) == 0) key.erase(0, kEd25519Prefix.size());
    std::replace(key.begin(), key.end(), '+', '-');
    std::replace(key.begin(), key.end(), '/', '_');
    while (!key.empty() && key.back() == '=') key.pop_back();
    if (key.find_first_not_of(kBase64UrlAlphabet) != std::string::npos) return "";
    return key.substr(0, kAccountTagLength);
}

json account_for_key(const json& previous, const json& archived, const std::string& pubkey) {
    json next = archived.is_object() ? archived : json::object();
    for (const char* name : {field::server, field::genesis_pubkey, field::tier1_epoch, field::tier1_chain, field::device_name, field::mesh_udp_port}) {
        if (!next.contains(name) && previous.is_object() && previous.contains(name)) next[name] = previous.at(name);
    }
    next[field::public_key] = pubkey;
    return next;
}

std::string mesh_transport_failure(bool started, int port, const json& mesh_status) {
    if (!started) return kMsgTransportNotStarted;
    int bound = 0;
    if (mesh_status.is_object()) {
        const auto it = mesh_status.find(field::dataplane_port);
        if (it != mesh_status.end() && it->is_number_integer()) bound = it->get<int>();
    }
    if (port != 0 && bound != port) {
        return fill(kMsgDataplanePortBusy, {std::to_string(port)});
    }
    return {};
}

AccountMatch account_match(const json& account, const std::string& pubkey, const std::string& user_id) {
    if (!account.is_object() || !account.contains(field::user_id) || account.at(field::user_id) == user_id) return AccountMatch::Own;
    return account.value(field::public_key, std::string{}) == pubkey ? AccountMatch::Conflict : AccountMatch::Stale;
}

std::string stale_account_file(const json& account) {
    const auto key = account.is_object() ? account.value(field::public_key, std::string{}) : std::string{};
    if (!key.empty()) return archived_account_file(key);
    const auto user = account.is_object() ? account.value(field::user_id, std::string{}) : std::string{};
    const auto tag = account_file_tag(user);
    return kArchivedUserAccountPrefix + (tag.empty() ? std::string(kUnknownValue) : tag) + kJsonSuffix;
}

std::pair<json, json> default_invite_permissions(const json& held, bool admin) {
    json granted = json::array();
    json dropped = json::array();
    for (const auto& permission : role_permissions(Role::User)) {
        if (admin || grants(held, permission.get<std::string>())) granted.push_back(permission);
        else dropped.push_back(permission);
    }
    if (granted.empty()) granted = nullptr;
    return {granted, dropped};
}

bool constant_time_equals(const std::string& candidate, const std::string& expected) {
    unsigned char difference = candidate.size() == expected.size() ? 0 : 1;
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto left = i < candidate.size() ? static_cast<unsigned char>(candidate[i]) : 0;
        difference |= static_cast<unsigned char>(left ^ static_cast<unsigned char>(expected[i]));
    }
    return difference == 0;
}

bool bearer_matches(const std::string& authorization, const std::string& api_key, const std::string& admin_key) {
    const std::string_view prefix = kBearerPrefix;
    if (authorization.size() <= prefix.size() || authorization.compare(0, prefix.size(), prefix) != 0) return false;
    const auto token = authorization.substr(prefix.size());
    const bool regular = !api_key.empty() && constant_time_equals(token, api_key);
    const bool admin = !admin_key.empty() && constant_time_equals(token, admin_key);
    return regular || admin;
}

bool remote_operation(Operation operation) {
    switch (operation) {
    case Operation::Status: case Operation::JoinStatus: case Operation::Devices: case Operation::Members:
    case Operation::MembersRole: case Operation::MembersPermissions: case Operation::DevicesAccess:
    case Operation::DevicesRemove: case Operation::Invites: case Operation::InvitesCancel: case Operation::DeviceCheck:
    case Operation::Tree: case Operation::TreeChildren: case Operation::TreeGroups: case Operation::TreeRename:
    case Operation::TreePermissions: case Operation::TreeInvites: case Operation::TreeMove: case Operation::RoutePermissions:
        return true;
    case Operation::PasskeyChallenge: case Operation::KeyHandoff: case Operation::Events: case Operation::Account:
    case Operation::Selection: case Operation::Memberships: case Operation::Enable: case Operation::Disable:
    case Operation::PasskeyRegister: case Operation::PasskeyUnlock: case Operation::KeyUnlock: case Operation::Join:
    case Operation::Egress: case Operation::Lock: case Operation::Device: case Operation::AccountAvatar:
    case Operation::InvitesAccept: case Operation::AccountDelete: case Operation::Forget: case Operation::MembershipsLeave:
    case Operation::Relay:
        return false;
    }
    return false;
}

bool nexus_request(const httplib::Request& req) {
    return req.path.rfind(kNexusPrefix, 0) == 0;
}

bool administers_tree(const json& path, const std::string& key) {
    if (key.empty() || !path.is_array()) return false;
    for (const auto& node : path) {
        for (const auto& entry : node.value(field::assignments, json::array())) {
            if (same_key(text(entry, field::management_pubkey), key) &&
                contains(entry.value(field::permissions, json::array()), Permission::Admin)) return true;
        }
    }
    return false;
}

namespace {
std::pair<int, std::string> service_access(const json& permissions, RouteFamily family, bool management) {
    if (!grants(permissions, Permission::ConnectPrivate) || !grants(permissions, service_permission(family))) {
        return {403, kMsgCallerLacksService};
    }
    if (management && (family != RouteFamily::Management || !contains(permissions, Permission::Admin))) {
        return {403, kMsgAdminRequired};
    }
    return {0, ""};
}
}

bool peer_allows_family(RouteFamily family) {
    if (!request_from_mesh_peer()) return true;
    return service_access(request_peer().permissions, family, family == RouteFamily::Management).first == 0;
}

json route_permissions(const nlohmann::ordered_json& routes) {
    json result = {{field::roles, json::array()}, {field::routes, json::array()}};
    for (const auto role : kRoles) {
        result[field::roles].push_back({{field::id, name(role)}, {field::permissions, role_permissions(role)}});
    }
    const auto append = [&](const std::string& family, const std::string& method, const json& paths, bool management) {
        json allowed = json::array();
        const auto known = parse_family(family);
        for (const auto& role : result[field::roles]) {
            if (known && service_access(role.at(field::permissions), *known, management).first == 0) allowed.push_back(role.at(field::id));
        }
        result[field::routes].push_back({{field::family, family}, {field::method, method}, {field::paths, paths}, {field::roles, allowed}});
    };
    for (const auto& route : routes) {
        if (parse_prefixes(route.value(field::prefixes, std::string())) == Prefixes::Internal) continue;
        for (const auto& path : route.at(field::paths)) {
            auto single = route;
            single[field::paths] = nlohmann::ordered_json::array({path});
            std::map<std::string, json> paths_by_method;
            for_each_catalog_claim(nlohmann::ordered_json::array({single}),
                [&](const std::string&, const std::string&, const std::string& method, const CatalogClaim& claim) {
                    auto& paths = paths_by_method[method];
                    if (paths.is_null()) paths = json::array();
                    paths.push_back(claim.raw);
                });
            for (const auto& entry : paths_by_method) append(route.at(field::family), entry.first, entry.second, false);
        }
    }
    for (const auto& route : nexus_routes()) {
        if (!remote_operation(route.operation)) continue;
        append(std::string(name(RouteFamily::Management)), std::string(name(route.method)),
            json::array({kNexusPrefix + std::string(route.path)}), true);
    }
    return result;
}

std::pair<int, std::string> mesh_request_access(const httplib::Request& req, bool management,
                                                const std::string& bridge_token) {
    if (!local_address(req.remote_addr)) return {403, kMsgIdentityNotFromIngress};
    if (bridge_token.empty() || req.get_header_value_count(kBridgeTokenHeaderName) != 1 ||
        !constant_time_equals(req.get_header_value(kBridgeTokenHeaderName), bridge_token)) {
        return {403, kMsgIdentityNotFromIngress};
    }
    for (const auto& name : kPeerHeaders) {
        if (req.get_header_value_count(name) != 1 || req.get_header_value(name).empty()) {
            return {403, kMsgCallerIdentityRequired};
        }
    }
    const auto family = parse_family(req.get_header_value(kFamilyHeader));
    if (!family) return {403, kMsgUnknownFamily};
    const auto permissions = parse_peer_permissions(req.get_header_value(kPeerPermissionsHeader));
    return service_access(permissions, *family, management);
}

std::pair<int, std::string> route_access(NexusListener listener, const httplib::Request& req, Operation operation,
                                         const std::string& bridge_token) {
    const bool loopback = local_address(req.remote_addr);
    if (listener == NexusListener::MeshIngress) {
        const auto access = mesh_request_access(req, true, bridge_token);
        if (access.first != 0) return access;
        return remote_operation(operation) ? std::make_pair(0, std::string()) :
            std::make_pair(403, std::string(kMsgLocalControllerOnly));
    }
    if (loopback) return {0, ""};
    if (listener == NexusListener::Management) return {403, kMsgLocalManagementOnly};
    if (private_network_address(req.remote_addr)) return {0, ""};
    return {403, kMsgRemoteRefused};
}

const char* const kPeerAuthorizationHeader = "X-Lemonade-Peer-Authorization";

std::pair<int, std::string> relay_target(const json& members, const std::string& self_node_id, const std::string& node_id) {
    if (node_id == self_node_id) return {400, kMsgRelayToSelf};
    const auto target = find_member(members, node_id);
    if (target.is_null()) return {404, kMsgNotInGroup};
    if (!target.value(field::is_inference, false)) return {409, kMsgNotLemonadeServer};
    // The federation forwards mesh packets only between devices that may connect, so a
    // refused device would also time out; the clear refusal comes first. Without the
    // network list the flag is unknown and the online state decides.
    if (target.value(field::can_connect_known, false) && !target.value(field::can_connect, false)) {
        return {409, kMsgConnectNotAllowed};
    }
    if (!target.value(field::is_online, false)) return {409, kMsgDeviceOffline};
    auto address = target.value(field::tunnel_ip, "");
    if (const auto slash = address.find('/'); slash != std::string::npos) address.resize(slash);
    if (address.empty()) return {409, kMsgNoMeshAddress};
    return {0, address};
}

namespace {
// The GUI aborts a host GET at 35 s, so a stalled health or models poll must not hold a
// lemond worker for the client's 300 s default. A large model takes minutes to load, so
// the relay waits an hour, which also releases the worker of a transport that died
// without a close.
constexpr long kRelayGetTimeoutSeconds = 30;
constexpr long kRelayPostTimeoutSeconds = 3600;

// The first request over a fresh mesh path, as right after lemond or the device started,
// often meets a connection that is still forming. The last repeat runs over a new mesh
// bridge: one whose connections failed this often is dead, for example after its mesh
// path changed.
constexpr std::array<int, 3> kRelayRetryDelaysMs{1000, 2000, 3000};

void relay_failed(httplib::Response& res, const std::string& node_id, const std::string& method, const std::string& path,
                  const RelayFailure& failure) {
    LOG(WARNING, kLogTag) << fill(kLogRelayFailed, {node_id, method, path.substr(0, path.find('?')), failure.detail}) << std::endl;
    res.status = failure.status;
    res.set_content(json{{field::error, failure.error}, {field::detail, failure.detail}}.dump(), kJsonContentType);
}
}

bool relay_retryable(const std::string& reason) {
    for (const char* text : kRelayRetryableReasons) {
        if (reason.find(text) != std::string::npos) return true;
    }
    return false;
}

RelayFailure relay_failure(int curl_code, const std::string& reason, long waited_seconds) {
    const auto detail = reason.empty() ? std::string(kMsgNoAnswer) : reason;
    if (curl_code == CURLE_OPERATION_TIMEDOUT) {
        return {504, fill(kMsgRelayTimeout, {std::to_string(waited_seconds)}), detail};
    }
    return {502, kMsgRelayUnreachable, detail};
}

void relay_http(uint16_t port, const std::string& node_id, const std::string& path, const httplib::Request& req, httplib::Response& res,
                const std::string& peer_authorization, const std::string& request_body, const std::function<uint16_t()>& reopen) {
    std::map<std::string, std::string> headers;
    if (!peer_authorization.empty()) headers[kAuthorizationHeader] = peer_authorization;
    if (req.has_header(kClientSessionHeader)) headers[kClientSessionHeader] = req.get_header_value(kClientSessionHeader);
    disable_caching(res);
    const bool read = req.method == name(HttpMethod::Get);
    const long timeout = read ? kRelayGetTimeoutSeconds : kRelayPostTimeoutSeconds;
    auto body = request_body;
    bool streamed = false;
    if (!read) {
        if (req.is_multipart_form_data()) {
            std::random_device random;
            const auto boundary = kRelayBoundaryPrefix + std::to_string(random()) + std::to_string(random()) + std::to_string(random());
            headers[kContentTypeHeader] = kMultipartContentTypePrefix + boundary;
            body = multipart_body(req.form, boundary);
        } else {
            headers[kContentTypeHeader] = req.has_header(kContentTypeHeader) ? req.get_header_value(kContentTypeHeader) : kJsonContentType;
        }
        const auto request = json::parse(body, nullptr, false);
        streamed = request.is_object() && request.value(field::stream, false);
    }
    // A POST is repeated as well: every kRelayRetryableReasons failure happened before
    // the device's server read the request.
    for (size_t attempt = 0;; ++attempt) {
        const auto url = nexus_user_key::loopback_url(port) + path;
        RelayFailure failure;
        try {
            if (read) {
                const auto reply = utils::HttpClient::get(url, headers, timeout, utils::HttpSecurityPolicy::TrustedLoopback);
                res.status = reply.status_code;
                res.set_content(reply.body, kJsonContentType);
                return;
            }
            if (streamed) {
                auto stream = std::make_shared<RelayStream>();
                stream->start(url, body, headers);
                std::string reply;
                std::string type;
                const auto status = stream->wait_for_status(reply, type);
                if (status != 0) {
                    if (status < 200 || status >= 300) {
                        res.status = status;
                        res.set_content(reply, type.empty() ? kJsonContentType : type);
                        return;
                    }
                    res.set_chunked_content_provider(type.empty() ? kEventStreamContentType : type,
                        [stream](size_t, httplib::DataSink& sink) { return stream->pull(sink); },
                        [stream](bool) { stream->abandon(); });
                    return;
                }
                failure = relay_failure(0, stream->failure(), timeout);
            } else {
                const auto reply = utils::HttpClient::post(url, body, headers, timeout, utils::HttpSecurityPolicy::TrustedLoopback);
                const auto type = reply.headers.find(kResponseContentTypeKey);
                res.status = reply.status_code;
                res.set_content(reply.body, type != reply.headers.end() ? type->second : kJsonContentType);
                return;
            }
        } catch (const utils::HttpClientException& e) {
            failure = relay_failure(e.curl_code(), e.what(), timeout);
        } catch (const std::exception& e) {
            failure = relay_failure(0, e.what(), timeout);
        }
        if (attempt >= kRelayRetryDelaysMs.size() || !relay_retryable(failure.detail)) {
            relay_failed(res, node_id, req.method, path, failure);
            return;
        }
        LOG(INFO, kLogTag) << fill(kLogRelayRetry, {node_id, failure.detail, std::to_string(kRelayRetryDelaysMs[attempt])}) << std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(kRelayRetryDelaysMs[attempt]));
        if (attempt + 1 == kRelayRetryDelaysMs.size() && reopen) {
            if (const auto fresh = reopen(); fresh != 0) {
                LOG(INFO, kLogTag) << fill(kLogRelayNewBridge, {node_id}) << std::endl;
                port = fresh;
            }
        }
    }
}

}

namespace nexus_access {
namespace {
// The C ABI reports every ln_auth_ed25519 failure as LN_ERR_AUTH, so the texts the SDK
// gives an unreachable federation on that path are recognized as well: its Tier 1
// directory found no server to verify, or the challenge never got an answer.
bool federation_unreachable(const std::string& message) {
    for (const char* reason : kFederationUnreachableReasons) {
        if (message.find(reason) != std::string::npos) return true;
    }
    return false;
}
// Genesis key discovery reached the servers but fewer than the required number agreed
// inside the network domain. The SDK reports it without an HTTP status, as LN_ERR_CONNECT,
// yet a retry changes nothing: the network's DNS or an explicit key does.
bool genesis_discovery_short(const std::string& message) {
    return message.find(kGenesisDiscoveryNeeds) != std::string::npos && message.find(kGenesisDiscoveryAgreeing) != std::string::npos;
}
}
#if defined(LEMONADE_ENABLE_NEXUS) && LEMONADE_ENABLE_NEXUS
SdkFailure sdk_failure(int code, const json& reply, int rejected_status) {
    const auto fallback = fill(kMsgSdkRequestFailed, {std::to_string(code)});
    const auto message = reply.is_object() ? reply.value(field::error, fallback) : fallback;
    if (std::find(kRateLimitedReplies.begin(), kRateLimitedReplies.end(), message) != kRateLimitedReplies.end()) {
        return {429, kMsgNetworkBusy, true};
    }
    if (genesis_discovery_short(message)) {
        return {502, message + fill(kMsgGenesisDiscoveryHint, {kEnvGenesisPubkey}), false};
    }
    // The SDK answers LN_ERR_CONNECT for no transport, a timeout and a 5xx. Neither that
    // nor an unreachable federation refuses this device.
    if (code == LN_ERR_CONNECT || federation_unreachable(message)) return {503, message, true};
    const int status = code == LN_ERR_AUTH ? 403 : code == LN_ERR_NOT_FOUND ? 404 : code == LN_ERR_REJECTED ? rejected_status : 502;
    SdkFailure failure{status, message, false};
    failure.identity_revoked = reply.is_object() && reply.value(field::identity_revoked, false);
    return failure;
}
// The vendored SDK (UPSTREAM.json) carries the route policy interface; the SDK
// enforces the catalog at the mesh ingress once lemond registers it.
bool route_policy_available() { return true; }
std::pair<int, std::string> handoff_failure(int code) {
    if (code == LN_ERR_PARSE || code == LN_ERR_NULL_ARG) return {400, kMsgEnvelopeMalformed};
    if (code == LN_ERR_AUTH || code == LN_ERR_REJECTED) {
        return {403, kMsgEnvelopeNotOpened};
    }
    return {500, fill(kMsgEnvelopeOpenFailed, {std::to_string(code)})};
}
}
namespace {
json sdk_call(const std::function<ln_error_t(char**)>& operation, int rejected_status = 502) {
    char* output = nullptr;
    const auto code = operation(&output);
    std::unique_ptr<char, decltype(&ln_free)> owned(output, ln_free);
    auto value = output ? json::parse(output, nullptr, false) : json::object();
    if (value.is_discarded()) throw NexusError(502, kMsgInvalidData);
    if (code != LN_OK) {
        const auto failure = nexus_access::sdk_failure(code, value, rejected_status);
        NexusError error(failure.status, failure.message, failure.retryable);
        error.identity_revoked = failure.identity_revoked;
        throw error;
    }
    return value;
}
std::string sdk_string(char* value) {
    std::unique_ptr<char, decltype(&ln_free)> owned(value, ln_free);
    return value ? value : "";
}
}
struct NexusManager::Session {
    using IdentityPtr = std::unique_ptr<ln_identity_t, decltype(&ln_identity_destroy)>;
    struct ClientPublication {
        std::shared_ptr<ClientSlot> slot;
        void publish(ln_client_t* value) {
            std::lock_guard<std::mutex> lock(slot->mutex);
            slot->client = value;
        }
        void withdraw() {
            if (!slot) return;
            std::lock_guard<std::mutex> lock(slot->mutex);
            slot->client = nullptr;
        }
        ~ClientPublication() { withdraw(); }
    };
    std::unique_ptr<ln_client_t, decltype(&ln_destroy)> client{nullptr, ln_destroy};
    // Declared after `client` so destructor/unwind withdraws `client_slot->client` before
    // `client` is destroyed, even if the Session constructor throws after publication.
    ClientPublication client_publication;
    IdentityPtr identity{nullptr, ln_identity_destroy};
    const IdentitySource source;
    std::unique_ptr<ln_handoff_t, decltype(&ln_identity_handoff_destroy)> handoff{nullptr, ln_identity_handoff_destroy};
    json identity_store = nullptr;  // the SDK's user store status at the last load attempt (User only)
    std::chrono::steady_clock::time_point store_retry_at{};
    std::chrono::seconds store_retry_delay{kRetryDelayInitial};
    std::filesystem::path root;
    int ingress_port;
    std::string bridge_token;
    int local_service_port;
    int mesh_port;
    bool genesis_key_set{false};
    std::string mesh_port_error;
    json account = json::object();
    bool locked{true};
    bool hold_locked{false};  // an explicit lock stops key unlock until the next key unlock or restart
    bool joined{false};
    bool reconnect{false};
    bool avatar_configured{false};
    std::chrono::steady_clock::time_point retry_at{};
    std::chrono::seconds retry_delay{kRetryDelayInitial};
    std::map<std::string, std::string> egress_ips;
    std::string node_id;
    std::string group_id;
    std::string tunnel_ip;
    std::string domain{kDefaultDomain};
    std::string region{kDefaultRegion};
    std::string host;               // bootstrap server: configured, remembered, or discovered
    std::string rp_id;              // configured, else the network's own value from /api/health
    std::string pubkey;
    std::string revoked_pubkey;  // the key the network revoked, until another key is in use
    SessionStatus detail{SessionStatus::Locked};
    std::string error;
    bool error_retryable{false};  // `error` is a failure to reach the federation, not a refusal
    bool refounded{false};        // the servers serve another chain under the pinned key
    json devices = json::array();
    json join_membership = nullptr;
    std::chrono::system_clock::time_point last_poll{std::chrono::system_clock::now()};
    const nlohmann::ordered_json catalog;  // mesh route catalog for vport 13305, or null
    std::string catalog_error;             // the SDK refused the catalog at the last join

    Session(const std::string& data_root, int port, std::string ingress_bridge_token, int local_port, int mesh_listener_port, nlohmann::ordered_json service_catalog,
            const ProcessRole& role, std::shared_ptr<ClientSlot> slot)
        : client_publication{std::move(slot)}, source(nexus_access::identity_source(role)), root(utils::path_from_utf8(data_root)),
          ingress_port(port), bridge_token(std::move(ingress_bridge_token)), local_service_port(local_port), mesh_port(mesh_listener_port), catalog(std::move(service_catalog)) {
        std::filesystem::create_directories(root);
#ifndef _WIN32
        std::filesystem::permissions(root, std::filesystem::perms::owner_all);
#endif
        std::ifstream input(root / kAccountFile);
        if (input) {
            auto saved = json::parse(input, nullptr, false);
            if (!saved.is_object()) throw NexusError(500, fill(kMsgAccountInvalid, {kAccountFile}));
            account = saved;
            note_legacy_join();
        }
        if (const auto value = utils::get_environment_variable_utf8(kEnvDomain); !value.empty()) domain = value;
        if (const auto value = utils::get_environment_variable_utf8(kEnvRegion); !value.empty()) region = value;
        if (const auto value = utils::get_environment_variable_utf8(kEnvServer); !value.empty()) host = value;
        if (const auto value = utils::get_environment_variable_utf8(kEnvRpId); !value.empty()) rp_id = value;
        int public_port = kDefaultServerPort;
        const auto configured_port = utils::get_environment_variable_utf8(kEnvPort);
        if (!configured_port.empty()) public_port = std::stoi(configured_port);
        if (public_port < 1 || public_port > kMaxPort) throw NexusError(400, kMsgInvalidServerPort);
        // The servers' certificates name their own FQDNs, not the network apex, so
        // without a configured host the bootstrap server comes from DNS discovery.
        if (host.empty()) host = account.value(field::server, std::string{});
        if (host.empty()) {
            char* out = nullptr;
            const auto code = ln_discover_servers(domain.c_str(), region.c_str(), static_cast<uint16_t>(public_port), &out);
            std::unique_ptr<char, decltype(&ln_free)> owned(out, ln_free);
            const auto found = out ? json::parse(out, nullptr, false) : json();
            const auto servers = found.is_object() ? found.value(field::servers, json::array()) : json::array();
            if (code != LN_OK || servers.empty() || !servers.front().is_object()) {
                throw NexusError(503, fill(kMsgNoServerFound,
                    {seip_name(), found.is_object() ? ": " + found.value(field::error, std::string{}) : std::string{}}));
            }
            host = servers.front().value(field::host, std::string{});
            account[field::server] = host;
            persist();
        }
        withdraw_client();
        client.reset(ln_create_tls(host.c_str(), static_cast<uint16_t>(public_port)));
        if (!client) throw NexusError(500, kMsgClientNotCreated);
        publish_client();
        // The region's SEIP records give the SDK more candidate servers for Genesis key
        // discovery and Tier 1 refresh when it knows fewer than three hosts.
        if (const auto code = ln_set_discovery_target(client.get(), domain.c_str(), region.c_str()); code != LN_OK) {
            LOG(WARNING, kLogTag) << fill(kLogDiscoveryTargetRefused, {seip_name(), std::to_string(code)}) << std::endl;
        }
        ln_set_session_moved_callback(client.get(), [](char* event_json, void*) {
            std::unique_ptr<char, decltype(&ln_free)> owned(event_json, ln_free);
            LOG(INFO, kLogTag) << kLogSessionMoved << (event_json ? event_json : "") << std::endl;
        }, nullptr);
        // The SDK answers a refused mesh request itself and reports it here, on an SDK
        // thread: one log line per event, no SDK call besides releasing the text.
        ln_set_ingress_denied_callback(client.get(), [](char* event_json, void*) {
            std::unique_ptr<char, decltype(&ln_free)> owned(event_json, ln_free);
            const auto event = event_json ? json::parse(event_json, nullptr, false) : json();
            const auto line = nexus_access::ingress_denied_log_line(event.is_object() ? event : json::object());
            if (event.is_object() && event.value(field::kind, "") == kIngressDeniedKind) LOG(WARNING, kLogTag) << line << std::endl;
            else LOG(INFO, kLogTag) << line << std::endl;
        }, nullptr);
        load_revoked_key();
        if (source == IdentitySource::System) {
            load_system_identity();
        } else if (source == IdentitySource::User) {
            load_user_identity();
        }
        // Tree, session and private-API calls go only to Tier 1 servers verified from this key.
        if (const auto genesis = utils::get_environment_variable_utf8(kEnvGenesisPubkey); !genesis.empty()) {
            if (ln_set_genesis_key(client.get(), genesis.c_str(), 0) != LN_OK) {
                throw NexusError(400, fill(kMsgGenesisKeyEnvInvalid, {kEnvGenesisPubkey}));
            }
            genesis_key_set = true;
        } else if (const auto pinned = account.value(field::genesis_pubkey, std::string{}); !pinned.empty()) {
            if (ln_set_genesis_key(client.get(), pinned.c_str(), 0) != LN_OK) {
                throw NexusError(500, fill(kMsgSavedGenesisKeyInvalid, {kAccountFile}));
            }
            genesis_key_set = true;
        }
        if (genesis_key_set) apply_epoch_floor();
    }
    ~Session() {
        withdraw_client();
        if (client) ln_mesh_disable(client.get());
    }
    std::string seip_name() const { return region + kSeipLabel + domain; }
    void publish_client() { client_publication.publish(client.get()); }
    void withdraw_client() { client_publication.withdraw(); }
    void adopt_identity(IdentityPtr next) {
        const auto key = sdk_string(ln_identity_pubkey(next.get()));
        if (key.empty()) throw NexusError(500, kMsgIdentityUnreadable);
        if (key == revoked_pubkey) throw NexusError(409, kMsgKeyRevokedUnlockAgain);
        if (identity) {
            if (key == pubkey) return;
            lock();
            hold_locked = false;
            node_id.clear();
            group_id.clear();
            tunnel_ip.clear();
            retry_at = {};
        }
        if (ln_set_identity(client.get(), next.get()) != LN_OK) throw NexusError(500, kMsgIdentityNotLoaded);
        identity = std::move(next);
        pubkey = key;
        forget_revoked_key();
        switch_account(key);
        const auto avatar_cache = utils::path_to_utf8(root / kAvatarCacheDir);
        avatar_configured = ln_account_avatar_configure(client.get(), identity.get(), avatar_cache.c_str()) == LN_OK;
        clear_error();
        LOG(INFO, kLogTag) << fill(kLogIdentityInUse, {pubkey, nexus_access::identity_source_name(source)}) << std::endl;
    }
    void load_system_identity() {
        const auto path = utils::path_to_utf8(root / kIdentityFile);
        IdentityPtr loaded(ln_identity_load(path.c_str()), ln_identity_destroy);
        if (!loaded) {
            if (std::filesystem::exists(root / kIdentityFile)) throw NexusError(500, fill(kMsgIdentityInvalid, {kIdentityFile}));
            loaded.reset(ln_identity_generate());
            if (!loaded || ln_identity_save(loaded.get(), path.c_str()) != LN_OK) throw NexusError(500, kMsgIdentityNotSaved);
        }
        adopt_identity(std::move(loaded));
    }
    // A store that is locked, refused or unsupported leaves the device without an
    // identity; there is no plaintext fallback. The next poll tries again with backoff.
    void load_user_identity() {
        ln_error_t code = LN_OK;
        IdentityPtr loaded(ln_identity_user_load(&code), ln_identity_destroy);
        if (loaded && !revoked_pubkey.empty() && sdk_string(ln_identity_pubkey(loaded.get())) == revoked_pubkey) {
            loaded.reset();
            code = ln_identity_user_remove() == LN_OK ? LN_ERR_NOT_FOUND : LN_ERR_REJECTED;
        }
        if (!loaded && code == LN_ERR_NOT_FOUND) loaded.reset(ln_identity_user_create(&code));
        char* out = nullptr;
        if (ln_identity_user_status(&out) == LN_OK && out) {
            auto status = json::parse(out, nullptr, false);
            if (status.is_object()) identity_store = status;
        }
        ln_free(out);
        if (!loaded) {
            error = kMsgStoreUnavailable + nexus_user_key::store_failure_text(code);
            error_retryable = false;
            LOG(WARNING, kLogTag) << fill(kLogStoreUnavailable, {error, identity_store.value(field::backend, kUnknownValue)}) << std::endl;
            store_retry_at = std::chrono::steady_clock::now() + store_retry_delay;
            store_retry_delay = std::min(store_retry_delay * 2, kRetryDelayMax);
            return;
        }
        store_retry_delay = kRetryDelayInitial;
        adopt_identity(std::move(loaded));
    }
    void require_identity() const {
        if (identity) return;
        if (source == IdentitySource::Handoff) {
            throw NexusError(409, kMsgWaitingForUserKey);
        }
        throw NexusError(409, error.empty() ? kMsgNoIdentity : error);
    }
    void switch_account(const std::string& key) {
        const auto bound = account.value(field::public_key, std::string{});
        if (bound == key) return;
        if (bound.empty()) {
            // A file from before public_key was recorded belongs to an unknown key. The
            // federation's user_id tells whose it is at the first authentication.
            if (account.contains(field::user_id)) return;
            account[field::public_key] = key;
            persist();
            return;
        }
        replace_account(nexus_access::stale_account_file(account), key);
    }
    void replace_account(const std::string& archive_name, const std::string& key) {
        const auto restore_path = root / nexus_access::archived_account_file(key);
        json archived;
        if (std::ifstream input(restore_path); input) {
            archived = json::parse(input, nullptr, false);
            if (!archived.is_object()) throw NexusError(500, kMsgArchivedAccountInvalid + restore_path.filename().string());
        }
        write_json(root / archive_name, account);
        account = nexus_access::account_for_key(account, archived, key);
        if (archived.is_object()) note_legacy_join();
        persist();
        std::error_code ec;
        std::filesystem::remove(restore_path, ec);
        LOG(INFO, kLogTag) << kLogAccountArchived << archive_name << std::endl;
    }
    static std::string machine_name() {
        char buffer[kHostNameBufferBytes] = {};
        if (gethostname(buffer, sizeof(buffer) - 1) != 0 || buffer[0] == '\0') return kDefaultDeviceName;
        std::string name = buffer;
        if (name.size() > kLocalSuffix.size() &&
            name.compare(name.size() - kLocalSuffix.size(), kLocalSuffix.size(), kLocalSuffix) == 0) {
            name.resize(name.size() - kLocalSuffix.size());
        }
        while (!name.empty() && name.back() == '.') name.pop_back();
        if (name.size() > kMaxNameBytes) name.resize(kMaxNameBytes);
        return name.empty() ? kDefaultDeviceName : name;
    }
    std::string device_name() const {
        const auto named = account.value(field::device_name, std::string{});
        return named.empty() ? machine_name() : named;
    }
    int mesh_udp_port() const {
        const auto it = account.find(field::mesh_udp_port);
        return it != account.end() && it->is_number_integer() ? it->get<int>() : 0;
    }
    void persist() { write_json(root / kAccountFile, account); }
    static void write_json(const std::filesystem::path& path, const json& value) {
        auto temporary = path;
        temporary += kTemporarySuffix;
        std::ofstream output(temporary);
        output << value.dump(2);
        output.close();
        if (!output) throw NexusError(500, kMsgAccountNotSaved);
        std::error_code ec;
        if (!utils::atomic_replace_file(temporary, path, ec)) throw NexusError(500, kMsgAccountNotReplaced);
    }
    void lock() {
        locked = true;
        joined = false;
        reconnect = false;
        egress_ips.clear();
        ln_mesh_port_stop(client.get());
        ln_mesh_disable(client.get());
        ln_set_session_token(client.get(), "");
        ln_set_link_token(client.get(), "");
        devices = json::array();
        detail = SessionStatus::Locked;
        clear_error();
    }
    void clear_error() {
        error.clear();
        error_retryable = false;
    }
    void set_error(const std::exception& e) {
        error = e.what();
        const auto* failure = dynamic_cast<const NexusError*>(&e);
        error_retryable = failure != nullptr && failure->retryable;
    }
    void note_failure(const std::exception& e) {
        set_error(e);
        detail = SessionStatus::Degraded;
        note_refounded();
        if (const auto* failure = dynamic_cast<const NexusError*>(&e); failure && failure->identity_revoked) {
            replace_key(kMsgKeyRevoked);
        }
    }
    void replace_key(const std::string& why) {
        if (!identity) return;
        const auto revoked = pubkey;
        remove_local_account();
        remember_revoked_key(revoked);
        identity.reset();
        pubkey.clear();
        node_id.clear();
        group_id.clear();
        tunnel_ip.clear();
        LOG(WARNING, kLogTag) << fill(kLogKeyRevoked, {revoked}) << std::endl;
        std::string next = source == IdentitySource::Handoff ? kMsgNewKeyFromTray : kMsgNewKeyInUse;
        try {
            if (source == IdentitySource::System) load_system_identity();
            else if (source == IdentitySource::User) load_user_identity();  // the store replaces the revoked key
        } catch (const std::exception& e) { next = e.what(); }
        if (!identity && source == IdentitySource::User) next = error;  // the store's failure text
        if (why.empty()) return;
        error = why + " " + next;
        error_retryable = false;
    }
    // The revoked key outlives this session: the mesh is disabled after a deletion, and
    // a restart must not take the same key from the user store or the tray again.
    std::filesystem::path revoked_key_path() const { return root / kRevokedKeyFile; }
    void remember_revoked_key(const std::string& key) {
        revoked_pubkey = key;
        write_json(revoked_key_path(), json{{field::public_key, key}});
    }
    void load_revoked_key() {
        std::ifstream input(revoked_key_path());
        if (!input) return;
        const auto saved = json::parse(input, nullptr, false);
        if (saved.is_object()) revoked_pubkey = saved.value(field::public_key, std::string{});
    }
    void forget_revoked_key() {
        revoked_pubkey.clear();
        std::error_code ec;
        std::filesystem::remove(revoked_key_path(), ec);
    }
    // First connect without a configured key: the SDK takes the key only when
    // several network hosts agree on it over verified HTTPS, then it stays pinned.
    void ensure_genesis_key() {
        if (genesis_key_set) return;
        const auto no_hints = json::array().dump();
        const auto found = sdk_call([&](auto out) { return ln_discover_genesis_key(client.get(), no_hints.c_str(), out); });
        account[field::genesis_pubkey] = found.at(field::genesis_pubkey);
        persist();
        genesis_key_set = true;
    }
    json authenticate_identity() {
        require_identity();
        ensure_genesis_key();
        auto result = sdk_call([&](auto out) { return ln_auth_ed25519(client.get(), out); });
        const auto user_id = result.at(field::user_id).get<std::string>();
        switch (nexus_access::account_match(account, pubkey, user_id)) {
        case nexus_access::AccountMatch::Conflict: throw NexusError(403, kMsgAccountNotOwned);
        case nexus_access::AccountMatch::Stale: replace_account(nexus_access::stale_account_file(account), pubkey); break;
        case nexus_access::AccountMatch::Own: break;
        }
        account[field::user_id] = user_id;
        if (account.value(field::public_key, std::string{}) != pubkey) {
            account[field::public_key] = pubkey;
            persist();
        }
        return result;
    }
    bool key_unlock() const {
        return nexus_access::parse_unlock_method(account.value(field::unlock, std::string{})) == UnlockMethod::DeviceKey;
    }
    bool has_network() const { return account.value(field::joined, false); }
    // Accounts written before `joined` was recorded always joined on their first unlock.
    void note_legacy_join() {
        if (!account.contains(field::joined) && (key_unlock() || account.contains(field::credential_id))) account[field::joined] = true;
    }
    void unlock_with_key(bool defer_join, bool replace_passkey = false) {
        require_identity();
        const bool passkey = account.contains(field::credential_id);
        if (passkey && !replace_passkey) throw NexusError(409, kMsgUnlocksWithPasskey);
        authenticate_identity();
        if (passkey) {
            account.erase(field::credential_id);
            LOG(INFO, kLogTag) << kLogPasskeyReplaced << pubkey << std::endl;
        }
        if (passkey || !key_unlock()) {
            account[field::unlock] = nexus_access::name(UnlockMethod::DeviceKey);
            persist();
        }
        hold_locked = false;
        locked = false;
        last_poll = std::chrono::system_clock::now();
        detail = joined ? SessionStatus::Running : SessionStatus::Ready;
        if (!defer_join && !joined) join("");
    }
    json private_call(HttpMethod method, const std::string& path, const std::string& body = "") {
        const std::string verb(nexus_access::name(method));
        auto value = sdk_call([&](auto out) { return ln_private_api_call(client.get(), verb.c_str(), path.c_str(), body.c_str(), out); });
        // The private API returns refusals as a JSON body rather than an SDK error code.
        if (value.is_object() && value.contains(field::error)) {
            const auto reason = text(value, field::error);
            if (reason.rfind(kPrivateApiRefusalPrefix, 0) == 0 && reason.find(kPrivateApiPermissionWord) != std::string::npos) {
                throw NexusError(403, kMsgNoPermissionForChange);
            }
            if (reason.find(kPrivateApiNotFound) != std::string::npos) throw NexusError(404, kMsgNodeGone);
            const auto failure = nexus_access::sdk_failure(LN_ERR_REJECTED, value, 502);
            throw NexusError(failure.status, failure.message, failure.retryable);
        }
        return value;
    }

    json read_avatar() {
        const auto state = [](AvatarState value) { return json{{field::state, nexus_access::name(value)}}; };
        if (!avatar_configured) return state(AvatarState::Unavailable);
        char* output = nullptr;
        const auto code = ln_account_avatar_get(client.get(), &output);
        std::unique_ptr<char, decltype(&ln_free)> owned(output, ln_free);
        if (code == LN_ERR_NOT_FOUND || code == LN_ERR_UNSUPPORTED) return state(AvatarState::Unsupported);
        if (code != LN_OK || !output) return state(AvatarState::Unavailable);
        try { return nexus_access::account_avatar(json::parse(output), group_id); }
        catch (const std::exception&) { return state(AvatarState::Unavailable); }
    }
    void set_assignment(const std::string& target, const std::string& key, const json& permissions) {
        const auto list = permissions.dump();
        char* output = nullptr;
        const auto code = permissions.empty()
            ? ln_remove_group_member(client.get(), target.c_str(), key.c_str(), &output)
            : ln_add_group_member(client.get(), target.c_str(), key.c_str(), list.c_str(), &output);
        std::unique_ptr<char, decltype(&ln_free)> owned(output, ln_free);
        if (code == LN_OK) return;
        const auto reply = output ? json::parse(output, nullptr, false) : json();
        const auto refusal = nexus_access::assignment_error(reply.is_object() ? text(reply, field::error) : "");
        throw NexusError(refusal.first, refusal.second);
    }
    bool group_admin() const {
        const auto self = find_member(devices, node_id);
        return self.is_object() && self.value(field::is_admin, false);
    }
    json group_children() {
        auto children = private_call(HttpMethod::Get, kTreeChildrenApi + group_id);
        if (!children.is_array()) throw NexusError(502, kMsgInvalidData);
        return children;
    }
    json scoped_tree_path(const std::string& id) {
        const auto fetch = [&](const std::string& current) { return private_call(HttpMethod::Get, kTreeNodeApi + current); };
        try {
            return nexus_access::tree_path(id, group_id, fetch);
        } catch (const NexusError& e) {
            if (e.status != 403) throw;
        }
        // A node outside this device's group may sit under a group this identity entered
        // through an invite. The federation still checks every permission.
        std::vector<std::string> roots{group_id};
        const auto listed = memberships().value(field::memberships, json::array());
        for (const auto& membership : listed.is_array() ? listed : json::array()) {
            if (const auto root = text(membership, field::node_id); !root.empty()) roots.push_back(root);
        }
        return nexus_access::tree_path(id, roots, fetch);
    }
    json memberships() {
        auto result = sdk_call([&](auto out) { return ln_memberships_list(client.get(), out); }, 409);
        if (!result.is_object() || (result.contains(field::memberships) && !result[field::memberships].is_array())) {
            throw NexusError(502, kMsgInvalidMemberships);
        }
        return result;
    }
    json create_invite(const std::string& target, const json& body, const json& held, bool admin) {
        const auto ttl = body.value(field::ttl_sec, kInviteTtlMaxSeconds);
        if (ttl < kInviteTtlMinSeconds || ttl > kInviteTtlMaxSeconds) throw NexusError(400, kMsgInviteLifetime);
        json requested = body.contains(field::permissions) ? body[field::permissions] : json();
        if (body.contains(field::role)) {
            if (!requested.is_null()) throw NexusError(400, kMsgRoleOrPermissions);
            if (!body[field::role].is_string()) throw NexusError(400, fill(kMsgSendString, {field::role}));
            requested = nexus_access::role_permissions(role_from(body[field::role].get<std::string>()));
        } else if (requested.is_null()) {
            // The federation's own default predates route families and would leave the
            // new device without svc:inference, so the user preset is the default here.
            auto defaults = nexus_access::default_invite_permissions(held, admin);
            if (!defaults.second.empty()) {
                LOG(INFO, kLogTag) << fill(kLogInvitePresetReduced, {defaults.second.dump()}) << std::endl;
            }
            requested = std::move(defaults.first);
        }
        const auto permissions = nexus_access::invite_permissions(requested);
        const auto list = permissions.is_null() ? std::string() : permissions.dump();
        auto result = sdk_call([&](auto out) {
            return ln_invite_create(client.get(), target.empty() ? nullptr : target.c_str(),
                list.empty() ? nullptr : list.c_str(), static_cast<uint32_t>(ttl), out);
        }, 409);
        return result;
    }
    void remove_local_account() {
        lock();
        std::error_code ec;
        for (const auto& name : {std::string(kIdentityFile), std::string(kAccountFile), std::string(kAccountFile) + kTemporarySuffix}) {
            std::filesystem::remove(root / name, ec);
        }
        std::filesystem::remove_all(root / kAvatarCacheDir, ec);
        std::filesystem::remove_all(root / kCertsDir, ec);
        account = json::object();
    }
    json describe_tree_node(const json& path) {
        bool ancestor_admin = false;
        for (size_t i = 1; i < path.size(); ++i) {
            ancestor_admin = ancestor_admin || contains(permissions_for(path[i].value(field::assignments, json::array()), pubkey), Permission::Admin);
        }
        return nexus_access::tree_entry(path.front(), pubkey, ancestor_admin);
    }
    static bool group_entry(const json& entry) {
        return nexus_access::parse_tree_kind(text(entry, field::kind)) == TreeKind::Group;
    }
    json tree_children(const std::string& id) {
        const auto path = scoped_tree_path(id);
        const auto parent = describe_tree_node(path);
        if (!group_entry(parent)) throw NexusError(400, kMsgOnlyGroupsContain);
        const auto children = private_call(HttpMethod::Get, kTreeChildrenApi + id);
        if (!children.is_array()) throw NexusError(502, kMsgInvalidChildren);
        json entries = json::array();
        for (const auto& child : children) {
            if (text(child, field::parent_id) != id || text(child, field::id).empty()) throw NexusError(502, kMsgInvalidHierarchyReply);
            auto child_path = path;
            child_path.insert(child_path.begin(), child);
            entries.push_back(describe_tree_node(child_path));
        }
        return {{field::parent, parent}, {field::children, entries}};
    }
    void refresh_devices() {
        const auto own = private_call(HttpMethod::Get, kTreeNodeApi + node_id);
        group_id = own.at(field::parent_id).get<std::string>();
        const auto group = private_call(HttpMethod::Get, kTreeNodeApi + group_id);
        const auto children = group_children();
        const auto peers = sdk_call([&](auto out) { return ln_mesh_peers(client.get(), out); });
        // Children leave out devices that joined this group from their own networks and
        // the devices of networks this identity joined; the SDK lists both. A failed list
        // stays null: the connect flags are then unknown, not false.
        json network = nullptr;
        try {
            network = sdk_call([&](auto out) { return ln_list_network_devices(client.get(), out); });
        } catch (const std::exception& e) {
            LOG(WARNING, kLogTag) << kLogNetworkDevicesFailed << e.what() << std::endl;
        }
        auto next = nexus_access::merge_members(group, children, peers, pubkey, node_id,
            mesh_status().value(field::peers, json::array()), network);
        for (auto it = egress_ips.begin(); it != egress_ips.end();) {
            const auto present = std::find_if(next.begin(), next.end(), [&](const json& device) {
                auto ip = device.value(field::tunnel_ip, "");
                if (const auto slash = ip.find('/'); slash != std::string::npos) ip.resize(slash);
                return device.value(field::node_id, "") == it->first && ip == it->second;
            });
            if (present == next.end()) {
                ln_mesh_close_egress(client.get(), it->second.c_str(), kMeshServicePort);
                it = egress_ips.erase(it);
            } else ++it;
        }
        devices = std::move(next);
    }
    uint16_t relay_port(const std::string& id) {
        if (locked) throw NexusError(423, kMsgUnlockFirst);
        if (!joined) throw NexusError(409, kMsgJoinFirst);
        const auto target = nexus_access::relay_target(devices, node_id, id);
        if (target.first != 0) throw NexusError(target.first, target.second);
        uint16_t port = 0;
        if (ln_mesh_open_egress(client.get(), target.second.c_str(), kMeshServicePort, &port) != LN_OK || !port) {
            throw NexusError(502, kMsgMeshConnectionFailed);
        }
        egress_ips[id] = target.second;
        return port;
    }
    uint16_t reopen_relay_port(const std::string& id) {
        if (const auto known = egress_ips.find(id); known != egress_ips.end()) {
            ln_mesh_close_egress(client.get(), known->second.c_str(), kMeshServicePort);
            egress_ips.erase(known);
        }
        return relay_port(id);
    }
    json mesh_status() {
        try { return sdk_call([&](auto out) { return ln_mesh_status(client.get(), out); }); }
        catch (const std::exception&) { return json::object(); }
    }
    json status() {
        auto mesh = mesh_status();
        json result = {{field::status, nexus_access::name(detail)}, {field::locked, locked}, {field::mesh_up, !locked && ln_mesh_is_active(client.get()) != 0},
            {field::node_id, node_id}, {field::group_node_id, group_id}, {field::tunnel_ip, tunnel_ip},
            {field::peer_count, mesh.value(field::peer_count, 0)}, {field::tunnel_mtu, mesh.value(field::tunnel_mtu, 0)},
            {field::mesh_udp_port, mesh_udp_port()}, {field::dataplane_port, mesh.value(field::dataplane_port, 0)},
            {field::mapped_endpoint, mesh.value(field::mapped_endpoint, "")}, {field::mapping_protocol, mesh.value(field::mapping_protocol, "")},
            {field::device_name, device_name()}, {field::hostname, machine_name()}, {field::server, host},
            {field::registered, account.contains(field::credential_id) || key_unlock()}, {field::has_network, has_network()},
            {field::unlock, nexus_access::name(key_unlock() ? UnlockMethod::DeviceKey : UnlockMethod::Passkey)}, {field::members, devices},
            {field::exposed, json::array({{{field::vport, kMeshServicePort}, {field::local_port, ingress_port}}})}, {field::error, error},
            {field::error_retryable, error_retryable}, {field::genesis_key_set, genesis_key_set}, {field::mesh_port, mesh_port_status()},
            {field::catalog_error, catalog_error}, {field::identity_source, nexus_access::identity_source_name(source)},
            {field::needs_user_key, !identity}, {field::public_key, pubkey}, {field::needs_rejoin, refounded},
            {field::revoked_public_key, revoked_pubkey}};
        if (source == IdentitySource::User) result[field::identity_store] = identity_store;
        if (!join_membership.is_null()) result[field::join_membership] = join_membership;
        return result;
    }
    json begin_handoff() {
        char* out = nullptr;
        handoff.reset(ln_identity_handoff_begin(&out));
        std::unique_ptr<char, decltype(&ln_free)> owned(out, ln_free);
        const auto request = out ? json::parse(out, nullptr, false) : json();
        if (!handoff || !request.is_object()) throw NexusError(500, kMsgHandoffNotStarted);
        return request;
    }
    void open_handoff(const json& envelope) {
        if (!envelope.is_string()) throw NexusError(400, fill(kMsgSendString, {field::identity_envelope}));
        if (!handoff) throw NexusError(409, fill(kMsgNoHandoff, {nexus_access::name(Operation::KeyHandoff)}));
        ln_error_t code = LN_OK;
        IdentityPtr received(ln_identity_handoff_open(handoff.get(), envelope.get_ref<const std::string&>().c_str(), &code), ln_identity_destroy);
        // The SDK wipes the ephemeral secret on the first open whatever the result.
        handoff.reset();
        if (!received) {
            const auto failure = nexus_access::handoff_failure(code);
            throw NexusError(failure.first, failure.second);
        }
        adopt_identity(std::move(received));
        if (!account.contains(field::credential_id) && !key_unlock()) {
            account[field::unlock] = nexus_access::name(UnlockMethod::DeviceKey);
            persist();
        }
    }
    json mesh_port_status() {
        json port = sdk_call([&](auto out) { return ln_mesh_port_status(client.get(), out); });
        if (!mesh_port_error.empty()) port[field::error] = mesh_port_error;
        return port;
    }
    // The SDK keeps the catalog with the mesh session, so every join registers it
    // again, before the service is exposed: without a catalog the SDK would bridge
    // the port raw.
    bool register_catalog() {
        catalog_error.clear();
        if (!catalog.is_object()) {
            catalog_error = kMsgNoCatalog;
            LOG(WARNING, kLogTag) << catalog_error << std::endl;
            return false;
        }
        const auto text = catalog.dump();
        const auto token_code = ln_mesh_service_set_bridge_token(client.get(), kMeshServicePort, bridge_token.c_str());
        if (token_code != LN_OK) {
            catalog_error = fill(kMsgCatalogRefused, {std::to_string(token_code)});
            LOG(WARNING, kLogTag) << catalog_error << std::endl;
            return false;
        }
        const auto code = ln_mesh_service_set_catalog(client.get(), kMeshServicePort, text.c_str());
        if (code != LN_OK) {
            catalog_error = fill(kMsgCatalogRefused, {std::to_string(code)});
            LOG(WARNING, kLogTag) << catalog_error << std::endl;
            return false;
        }
        LOG(INFO, kLogTag) << fill(kLogCatalogRegistered, {std::to_string(catalog.value(field::version, uint64_t{0})),
            std::to_string(catalog.value(field::families, nlohmann::ordered_json::array()).size())}) << std::endl;
        return true;
    }
    void start_mesh_port() {
        mesh_port_error.clear();
        const auto cert_dir = utils::path_to_utf8(root / kCertsDir / kGroupLoopbackCertDir);
        std::error_code ec;
        std::filesystem::create_directories(root / kCertsDir / kGroupLoopbackCertDir, ec);
        ln_mesh_port_set_cert_dir(client.get(), cert_dir.c_str());
        const auto local = nexus_user_key::loopback_url(local_service_port);
        const auto started = ln_mesh_port_start(client.get(), static_cast<uint16_t>(mesh_port), local.c_str());
        if (started == LN_ERR_PORT_IN_USE) {
            mesh_port_error = kMsgMeshPortBusy;
        } else if (started != LN_OK) {
            mesh_port_error = fill(kMsgMeshPortFailed, {std::to_string(started)});
        }
    }
    json selection(const std::string& method, const json& body) {
        if (method == name(HttpMethod::Post)) {
            const auto value = body.contains(field::target) ? body[field::target] : json(nullptr);
            if (!value.is_null() && !value.is_string()) throw NexusError(400, kMsgTargetForm);
            if (body.contains(field::peer_key) && !body[field::peer_key].is_string()) throw NexusError(400, fill(kMsgSendString, {field::peer_key}));
            const auto target = value.is_string() ? value.get<std::string>() : std::string();
            const auto key = body.value(field::peer_key, std::string());
            if (!nexus_access::selection_key_allowed(target, key)) {
                throw NexusError(400, kMsgAutoNoPeerKey);
            }
            const auto code = ln_mesh_port_set_selection(client.get(), target.empty() ? nullptr : target.c_str(),
                key.empty() ? nullptr : key.c_str());
            if (code == LN_ERR_NOT_FOUND) throw NexusError(404, kMsgNotInGroup);
            if (code == LN_ERR_AUTH) throw NexusError(403, kMsgMayNotConnect);
            if (code == LN_ERR_REJECTED) throw NexusError(409, kMsgSelectionRejected);
            if (code != LN_OK) throw NexusError(502, kMsgSelectionRefused);
        }
        const auto port = mesh_port_status();
        auto reply = port.value(field::selection, json::object());
        reply[field::port] = port.value(field::port, 0);
        reply[field::running] = port.value(field::running, false);
        return reply;
    }
    void join(const std::string& code) {
        if (locked) throw NexusError(423, kMsgUnlockBeforeJoin);
        if (ingress_port <= 0) throw NexusError(503, kMsgNoIngressListener);
        detail = SessionStatus::Joining;
        ln_set_link_token(client.get(), code.c_str());
        if (ln_set_inference_node(client.get(), 1) != LN_OK) throw NexusError(500, kMsgJoinAsServerFailed);
        // The join names the device; a name the SDK refuses (too long, or with a
        // character peers would drop) leaves the server default, renamed below.
        ln_set_device_name(client.get(), device_name().c_str());
        json joined_result;
        try { joined_result = sdk_call([&](auto out) { return ln_join_network(client.get(), device_name().c_str(), "", out); }); }
        catch (const std::exception& e) {
            ln_set_link_token(client.get(), "");
            note_failure(e);
            throw;
        }
        ln_set_link_token(client.get(), "");
        node_id = joined_result.at(field::node_id).get<std::string>();
        tunnel_ip = joined_result.at(field::tunnel_ip).get<std::string>();
        // A code used by a device that already has a node does not move it: the device
        // stays in its own network and the code makes it a member of the code's group.
        join_membership = joined_result.value(field::membership, json(nullptr));
        if (!register_catalog()) {
            lock();
            throw NexusError(502, catalog_error);
        }
        start_mesh_transport();
        joined = true;
        reconnect = true;
        retry_delay = kRetryDelayInitial;
        detail = SessionStatus::Running;
        clear_error();
        if (!account.value(field::joined, false)) {
            account[field::joined] = true;
            persist();
        }
        start_mesh_port();
        remember_tier1_epoch();
        try {
            refresh_devices();
            // The join names the node it creates. A returning device renamed while
            // it was away still needs the write; it commits through Tier 1
            // consensus, so an unchanged name sends none.
            const auto self = find_member(devices, node_id);
            if (!self.is_object() || self.value(field::device_name, std::string{}) != device_name()) {
                const auto updates = json{{field::hostname, device_name()}}.dump();
                sdk_call([&](auto out) { return ln_update_node(client.get(), node_id.c_str(), updates.c_str(), out); });
                refresh_devices();
            }
        } catch (const std::exception& e) { set_error(e); }
    }
    // A fixed mesh_udp_port binds exclusively, so a router mapping or a manual port
    // forward to it stays valid; the SDK moves the dataplane when the port differs
    // from the one in use.
    void start_mesh_transport() {
        const auto port = mesh_udp_port();
        const auto config = json{{field::listen_port, port}}.dump();
        const auto service = kLoopbackTcpServicePrefix + std::to_string(ingress_port);
        const bool started = ingress_port > 0 &&
            ln_mesh_service_set_bridge_token(client.get(), kMeshServicePort, bridge_token.c_str()) == LN_OK &&
            (port == 0 ? ln_mesh_enable(client.get()) : ln_mesh_enable_config(client.get(), config.c_str())) == LN_OK &&
            ln_mesh_expose_service(client.get(), kMeshServicePort, service.c_str()) == LN_OK;
        const auto failure = nexus_access::mesh_transport_failure(started, port, mesh_status());
        if (failure.empty()) return;
        lock();
        error = failure;
        throw NexusError(502, failure);
    }
    // The lowest epoch the SDK accepts, for the chain the device last verified. A floor
    // stored before the chain was recorded (an earlier release) could belong to a network
    // that was since founded again, so it is dropped rather than applied to any chain.
    void apply_epoch_floor() {
        const auto chain = account.value(field::tier1_chain, std::string{});
        const auto epoch = account.value(field::tier1_epoch, uint64_t{0});
        if (!chain.empty() && epoch != 0 && ln_set_epoch_floor(client.get(), chain.c_str(), epoch) == LN_OK) return;
        if (account.contains(field::tier1_epoch) || account.contains(field::tier1_chain)) {
            account.erase(field::tier1_epoch);
            account.erase(field::tier1_chain);
            persist();
        }
    }
    // A membership of another chain under the pinned key means the network was founded
    // again: the SDK neither follows it nor applies the floor, and status reports
    // needs_rejoin until the user forgets this network and joins it again.
    void remember_tier1_epoch() {
        try {
            const auto membership = sdk_call([&](auto out) { return ln_tier1_membership(client.get(), out); });
            refounded = membership.value(field::refounded, false);
            if (refounded) return;
            const auto epoch = nexus_access::newer_tier1_epoch(membership, account.value(field::tier1_epoch, uint64_t{0}));
            const auto chain = membership.value(field::chain, std::string{});
            if (epoch != 0 && !chain.empty()) {
                account[field::tier1_epoch] = epoch;
                account[field::tier1_chain] = chain;
                persist();
            }
        } catch (const std::exception&) {}
    }
    void note_refounded() {
        try {
            const auto membership = sdk_call([&](auto out) { return ln_tier1_membership(client.get(), out); });
            refounded = membership.value(field::refounded, false);
        } catch (const std::exception&) {}
    }
    void poll() {
        const auto now = std::chrono::system_clock::now();
        const auto elapsed = now - last_poll;
        last_poll = now;
        if (!locked && elapsed > kIdleLockAfter) lock();
        if (!identity) {
            if (source == IdentitySource::User && std::chrono::steady_clock::now() >= store_retry_at) load_user_identity();
            if (!identity) return;
        }
        if (locked) {
            if (!key_unlock() || !has_network() || hold_locked || std::chrono::steady_clock::now() < retry_at) return;
            try { unlock_with_key(false); }
            catch (const std::exception& e) {
                note_failure(e);
                retry_at = std::chrono::steady_clock::now() + retry_delay;
                retry_delay = std::min(retry_delay * 2, kRetryDelayMax);
            }
            return;
        }
        if (!reconnect || std::chrono::steady_clock::now() < retry_at) return;
        try {
            // The SDK binds a session to the Tier 1 server that issued it and drops the
            // session when that server leaves Tier 1; the mesh can stay up while every
            // private call is refused, so the flag decides, not the mesh state.
            if (!joined || !ln_mesh_is_active(client.get()) || nexus_access::session_dropped(mesh_status())) {
                ln_mesh_disable(client.get());
                ln_set_session_token(client.get(), "");
                egress_ips.clear();
                joined = false;
                join("");
            }
            else {
                refresh_devices();
                remember_tier1_epoch();
                clear_error();
                detail = SessionStatus::Running;
            }
        } catch (const std::exception& e) {
            note_failure(e);
            if (nexus_access::session_dropped(mesh_status())) {
                ln_mesh_disable(client.get());
                ln_set_session_token(client.get(), "");
                egress_ips.clear();
                joined = false;
                retry_at = std::chrono::steady_clock::now() + kSessionDropRetryDelay;
                return;
            }
            retry_at = std::chrono::steady_clock::now() + retry_delay;
            retry_delay = std::min(retry_delay * 2, kRetryDelayMax);
        }
    }
    static bool tree_node_operation(Operation operation) {
        switch (operation) {
        case Operation::TreeChildren: case Operation::TreeGroups: case Operation::TreeRename: case Operation::TreePermissions:
        case Operation::TreeInvites: case Operation::TreeMove:
            return true;
        default:
            return false;
        }
    }
    json request(Operation operation, const std::string& method, const std::string& id, const json& body, const std::string& caller_key) {
        try {
            if (!caller_key.empty()) {
                if (locked) throw NexusError(423, kMsgUnlockFirst);
                const auto require_admin = [&](const std::string& node) {
                    if (!nexus_access::administers_tree(scoped_tree_path(node), caller_key)) {
                        throw NexusError(403, kMsgCallerNotAdmin);
                    }
                };
                require_admin(group_id);
                if (tree_node_operation(operation)) {
                    require_admin(id);
                    if (operation == Operation::TreeMove) require_admin(body.at(field::parent_id).get<std::string>());
                }
            }
            return dispatch(operation, method, id, body);
        }
        catch (const NexusError& e) {
            // A federation that cannot be reached is not a refusal: the device stays
            // unlocked and joined, and status reports the outage until the next success.
            if (e.retryable && !locked) note_failure(e);
            throw;
        }
    }
    json dispatch(Operation operation, const std::string& method, const std::string& id, const json& body) {
        if (operation == Operation::Status) return status();
        if (operation == Operation::Selection) return selection(method, body);
        if (operation == Operation::Device) {
            if (!body.contains(field::device_name) && !body.contains(field::mesh_udp_port)) {
                throw NexusError(400, fill(kMsgSendEither, {field::device_name, field::mesh_udp_port}));
            }
            if (body.contains(field::device_name)) {
                const auto name = body.at(field::device_name).get<std::string>();
                if (name.empty() || name.size() > kMaxNameBytes) throw NexusError(400, kMsgDeviceName);
                if (joined && !locked) {
                    const auto updates = json{{field::hostname, name}}.dump();
                    sdk_call([&](auto out) { return ln_update_node(client.get(), node_id.c_str(), updates.c_str(), out); });
                }
                account[field::device_name] = name;
                persist();
            }
            if (body.contains(field::mesh_udp_port)) {
                const auto& value = body.at(field::mesh_udp_port);
                if (!value.is_number_integer() || value.get<int64_t>() < 0 || value.get<int64_t>() > kMaxPort) {
                    throw NexusError(400, kMsgUdpPort);
                }
                const auto port = value.get<int>();
                if (port != mesh_udp_port()) {
                    account[field::mesh_udp_port] = port;
                    persist();
                    if (joined && !locked) start_mesh_transport();
                }
            }
            return status();
        }
        if (operation == Operation::PasskeyChallenge) {
            const auto authenticated = authenticate_identity();
            const auto user_id = authenticated.at(field::user_id).get<std::string>();
            const auto challenge = sdk_call([&](auto out) { return ln_auth_passkey_challenge(client.get(), user_id.c_str(), out); });
            if (rp_id.empty()) {
                // The RP ID is the network's, not this host's: WebAuthn binds the credential to it.
                const auto health = sdk_call([&](auto out) { return ln_health(client.get(), out); });
                rp_id = health.value(field::rp_id, std::string{});
                if (rp_id.empty()) throw NexusError(502, kMsgNoRpId);
            }
            return {{field::challenge, challenge.at(field::challenge)}, {field::user_id, user_id}, {field::rp_id, rp_id},
                {field::credential_id, account.value(field::credential_id, "")}};
        }
        if (operation == Operation::PasskeyRegister) {
            if (account.contains(field::credential_id)) throw NexusError(409, kMsgPasskeyExists);
            if (key_unlock()) throw NexusError(409, kMsgUnlocksWithDeviceKey);
            if (!account.contains(field::user_id)) throw NexusError(409, kMsgChallengeFirst);
            const auto authenticated = authenticate_identity();
            const auto user_id = authenticated.at(field::user_id).get<std::string>();
            const auto credential_id = body.at(field::credential_id).get<std::string>();
            const auto x = body.at(field::public_key_x).get<std::string>();
            const auto y = body.at(field::public_key_y).get<std::string>();
            sdk_call([&](auto out) { return ln_register_passkey(client.get(), user_id.c_str(), credential_id.c_str(), x.c_str(), y.c_str(), out); });
            account[field::credential_id] = credential_id;
            persist();
            return status();
        }
        if (operation == Operation::KeyHandoff) return begin_handoff();
        if (operation == Operation::KeyUnlock) {
            if (body.contains(field::identity_envelope)) open_handoff(body.at(field::identity_envelope));
            unlock_with_key(body.value(field::defer_join, !has_network()), body.value(field::replace_passkey, false));
            return status();
        }
        if (operation == Operation::PasskeyUnlock) {
            if (key_unlock()) throw NexusError(409, kMsgUnlocksWithDeviceKey);
            const auto& assertion = body.at(field::passkey_assertion);
            if (!account.contains(field::credential_id) || assertion.at(field::credential_id) != account.at(field::credential_id)) throw NexusError(403, kMsgUseRegisteredPasskey);
            auto encoded = assertion.at(field::authenticator_data).get<std::string>();
            std::replace(encoded.begin(), encoded.end(), '-', '+');
            std::replace(encoded.begin(), encoded.end(), '_', '/');
            while (encoded.size() % 4) encoded += '=';
            const auto bytes = utils::JsonUtils::base64_decode(encoded);
            if (bytes.size() < kAuthenticatorDataMinBytes ||
                (static_cast<unsigned char>(bytes[kAuthenticatorFlagsOffset]) & kUserPresentAndVerified) != kUserPresentAndVerified) {
                throw NexusError(403, kMsgPasskeyVerification);
            }
            const auto payload = json{{field::assertion, assertion}}.dump();
            const auto authenticated = sdk_call([&](auto out) { return ln_auth_passkey(client.get(), payload.c_str(), out); });
            if (authenticated.at(field::user_id) != account.at(field::user_id)) {
                ln_set_session_token(client.get(), "");
                throw NexusError(403, kMsgPasskeyMismatch);
            }
            authenticate_identity();
            locked = false;
            last_poll = std::chrono::system_clock::now();
            detail = joined ? SessionStatus::Running : SessionStatus::Ready;
            if (!body.value(field::defer_join, false) && !joined) join("");
            return status();
        }
        if (operation == Operation::Lock) { hold_locked = true; lock(); return status(); }
        if (operation == Operation::Forget) {
            if (!refounded) throw NexusError(409, kMsgNotRefounded);
            ln_mesh_disable(client.get());
            ln_set_session_token(client.get(), "");
            egress_ips.clear();
            joined = false;
            remove_local_account();
            refounded = false;
            return {{field::forgotten, true}};
        }
        if (operation == Operation::InvitesCancel) return {{field::cancelled, true}, {field::revoked, false}};
        if (locked) throw NexusError(423, kMsgUnlockFirst);
        if (operation == Operation::DeviceCheck) {
            // Advisory: the federation still refuses a collision on join or rename, so
            // two devices checking the same name at once cannot both win.
            const auto name = body.contains(field::name) ? body.value(field::name, std::string{}) : body.value(field::device_name, std::string{});
            if (name.empty() || name.size() > kMaxNameBytes) throw NexusError(400, kMsgDeviceName);
            const auto code = body.value(field::code, std::string{});
            if (joined && code.empty()) {
                return sdk_call([&](auto out) { return ln_check_device_name(client.get(), name.c_str(), group_id.c_str(), "", out); });
            }
            if (!nexus_access::invite_code(code)) throw NexusError(400, kMsgInviteCodeForGroup);
            return sdk_call([&](auto out) { return ln_check_device_name(client.get(), name.c_str(), "", code.c_str(), out); });
        }
        if (operation == Operation::Join) {
            const auto code = body.at(field::code).get<std::string>();
            if (!nexus_access::invite_code(code)) throw NexusError(400, kMsgInviteCode);
            if (joined) throw NexusError(409, kMsgAlreadyJoined);
            join(code);
            return status();
        }
        if (!joined) throw NexusError(409, kMsgJoinFirst);
        if (operation == Operation::InvitesAccept) {
            const auto code = body.at(field::code).get<std::string>();
            if (!nexus_access::invite_code(code)) throw NexusError(400, kMsgInviteCode);
            auto result = sdk_call([&](auto out) { return ln_invite_accept(client.get(), code.c_str(), out); }, 409);
            refresh_devices();
            return result;
        }
        if (operation == Operation::Memberships) {
            auto result = memberships();
            result[field::group_node_id] = group_id;
            return result;
        }
        if (operation == Operation::MembershipsLeave) {
            if (id == group_id) throw NexusError(403, kMsgOwnGroupNotLeft);
            sdk_call([&](auto out) { return ln_membership_leave(client.get(), id.c_str(), out); }, 409);
            return {{field::left, true}, {field::node_id, id}};
        }
        if (operation == Operation::AccountDelete) {
            if (body.value(field::account_id, "") != group_id || body.value(field::member_id, "") != account.value(field::user_id, "") ||
                body.value(field::device_node_id, "") != node_id) throw NexusError(409, kMsgAccountChanged);
            if (body.value(field::confirm, "") != kDeleteConfirmation) throw NexusError(400, kMsgConfirmDelete);
            auto result = sdk_call([&](auto out) { return ln_account_delete(client.get(), out); }, 409);
            if (text(result, field::status) == kAccountDeletedStatus) replace_key("");
            return result;
        }
        if (operation == Operation::Account) {
            refresh_devices();
            auto result = nexus_access::account_summary(devices, group_id, node_id, account.value(field::user_id, ""));
            result[field::devices] = devices;
            result[field::avatar] = read_avatar();
            return result;
        }
        if (operation == Operation::AccountAvatar) {
            if (body.value(field::account_id, "") != group_id || body.value(field::member_id, "") != account.value(field::user_id, "") ||
                body.value(field::device_node_id, "") != node_id) throw NexusError(409, kMsgAccountChanged);
            const auto current = read_avatar();
            const auto state = nexus_access::parse_avatar_state(text(current, field::state));
            if (state == AvatarState::Unsupported) throw NexusError(501, kMsgAvatarUnsupported);
            if (state != AvatarState::Ready) throw NexusError(502, kMsgAvatarUnavailable);
            if (!current.at(field::can_write).get<bool>()) throw NexusError(403, kMsgAvatarNotWritable);
            if (body.at(field::revision) != current.at(field::revision)) throw NexusError(409, kMsgAvatarChanged);
            const auto revision = current.at(field::revision).get<uint64_t>();
            if (revision >= kMaxSafeInteger) throw NexusError(409, kMsgAvatarRevisionLimit);
            const auto& image = body.at(field::image);
            if (!image.is_null() && !image.is_string()) throw NexusError(400, kMsgAvatarForm);
            const auto data = image.is_null() ? std::string() : image.get<std::string>();
            if (data.size() > kMaxAvatarImageBytes || (!data.empty() && data.rfind(kPngDataUrlPrefix, 0) != 0)) throw NexusError(400, kMsgAvatarTooLarge);
            const auto record = sdk_call([&](auto out) { return ln_account_avatar_sign(identity.get(), group_id.c_str(), data.c_str(), revision + 1, out); });
            char* output = nullptr;
            const auto encoded = record.dump();
            const auto code = ln_account_avatar_put(client.get(), encoded.c_str(), data.c_str(), &output);
            std::unique_ptr<char, decltype(&ln_free)> owned(output, ln_free);
            const auto result = output ? json::parse(output, nullptr, false) : json();
            if (code != LN_OK) {
                const auto message = result.is_object() ? result.value(field::error, kMsgAvatarNotSaved) : kMsgAvatarNotSaved;
                throw NexusError(code == LN_ERR_AUTH ? 403 : code == LN_ERR_REJECTED ? 409 : code == LN_ERR_NOT_FOUND ? 501 : 502, message);
            }
            return nexus_access::account_avatar(result, group_id);
        }
        if (operation == Operation::Tree) return tree_children(group_id);
        if (operation == Operation::TreeChildren) return tree_children(id);
        if (tree_node_operation(operation)) {
            const auto chain = scoped_tree_path(id);
            const auto target = describe_tree_node(chain);
            if (operation == Operation::TreeMove) {
                const auto parent_id = body.at(field::parent_id).get<std::string>();
                if (parent_id == id) throw NexusError(400, kMsgMoveUnderSelf);
                const auto destination = describe_tree_node(scoped_tree_path(parent_id));
                if (!group_entry(destination)) throw NexusError(400, kMsgMoveIntoGroup);
                if (!destination.at(field::can_add_group).get<bool>()) throw NexusError(403, kMsgNoAddPermission);
                auto result = sdk_call([&](auto out) { return ln_move_node(client.get(), id.c_str(), parent_id.c_str(), out); }, 409);
                refresh_devices();
                return result;
            }
            if (!group_entry(target)) throw NexusError(400, kMsgSelectGroup);
            if (operation == Operation::TreeInvites) {
                if (!target.at(field::can_add_group).get<bool>()) throw NexusError(403, kMsgNoInvitePermission);
                const auto name = body.value(field::device_name, std::string());
                if (name.size() > kMaxNameBytes) throw NexusError(400, kMsgName);
                auto result = create_invite(id, body, target.at(field::permissions), target.at(field::is_admin).get<bool>());
                if (!name.empty()) result[field::device_name] = name;
                return result;
            }
            if (operation == Operation::TreeGroups || operation == Operation::TreeRename) {
                const bool create = operation == Operation::TreeGroups;
                if (!target.at(create ? field::can_add_group : field::can_rename).get<bool>()) throw NexusError(403, kMsgNoChangeGroupPermission);
                const auto name = body.at(field::name).get<std::string>();
                if (name.empty() || name.size() > kMaxNameBytes || name.find_first_not_of(kBlank) == std::string::npos) throw NexusError(400, kMsgGroupName);
                const auto result = create
                    ? private_call(HttpMethod::Post, kTreeNodeCreateApi, json{{field::parent_id, id}, {field::type, nexus_access::name(NodeType::Customer)}, {field::hostname, name}}.dump())
                    : private_call(HttpMethod::Post, kTreeNodeUpdateApi + id, json{{field::hostname, name}}.dump());
                if (!result.value(field::success, false)) throw NexusError(502, kMsgGroupNotSaved);
                return result;
            }
            if (!target.at(field::can_manage).get<bool>()) throw NexusError(403, kMsgAdminWithAssignments);
            const auto member = scoped_tree_path(body.at(field::member_node_id).get<std::string>()).front();
            if (nexus_access::parse_node_type(text(member, field::type)) != NodeType::Endpoint) throw NexusError(400, kMsgChooseDevice);
            const auto key = text(member, field::mgmt_pubkey);
            if (key.empty() || nexus_access::same_key(key, pubkey)) throw NexusError(403, kMsgOwnAccess);
            const bool admin = body.at(field::admin).get<bool>();
            if (!admin && nexus_access::same_key(key, text(chain.front(), field::mgmt_pubkey))) throw NexusError(403, kMsgCreatorAdministers);
            const auto permissions = nexus_access::group_permissions(body.at(field::permissions), admin);
            set_assignment(id, key, permissions);
            return tree_children(id);
        }
        if (operation == Operation::Devices) { refresh_devices(); return devices; }
        if (operation == Operation::Members) {
            refresh_devices();
            return {{field::group_node_id, group_id}, {field::can_manage, group_admin()}, {field::members, devices}};
        }
        if (operation == Operation::Invites) {
            const auto name = body.value(field::device_name, std::string());
            if (name.size() > kMaxNameBytes) throw NexusError(400, kMsgName);
            const auto self = find_member(devices, node_id);
            auto result = create_invite("", body, self.is_object() ? self.value(field::permissions, json::array()) : json::array(),
                self.is_object() && self.value(field::is_admin, false));
            if (!name.empty()) result[field::device_name] = name;
            return result;
        }
        refresh_devices();
        if (operation == Operation::Egress) {
            const auto peer_id = body.at(field::node_id).get<std::string>();
            const auto target = find_member(devices, peer_id);
            if (target.is_null() || peer_id == node_id) throw NexusError(404, kMsgChooseAnotherMember);
            auto ip = target.at(field::tunnel_ip).get<std::string>();
            if (auto slash = ip.find('/'); slash != std::string::npos) ip.resize(slash);
            uint16_t port = 0;
            if (ln_mesh_open_egress(client.get(), ip.c_str(), kMeshServicePort, &port) != LN_OK || !port) throw NexusError(502, kMsgEgressFailed);
            egress_ips[peer_id] = ip;
            return {{field::node_id, peer_id}, {field::loopback_port, port}, {field::endpoint, nexus_user_key::loopback_url(port)}};
        }
        if (id.empty()) throw NexusError(404, kMsgUnknownNetwork);
        const auto target = find_member(devices, id);
        if (target.is_null()) throw NexusError(404, kMsgNotInGroup);
        if (operation == Operation::DevicesRemove) {
            if (id == node_id) throw NexusError(404, kMsgChooseAnotherMember);
            if (!target.at(field::can_remove).get<bool>()) throw NexusError(403, kMsgNoRemovePermission);
            const auto removed_key = target.at(field::management_pubkey).get<std::string>();
            private_call(HttpMethod::Post, kTreeNodeDeleteApi + id, json::object().dump());
            if (group_admin()) set_assignment(group_id, removed_key, json::array());
            refresh_devices();
            return {{field::removed, true}};
        }
        if (operation == Operation::DevicesAccess) {
            if (method == name(HttpMethod::Post)) {
                if (!group_admin()) throw NexusError(403, kMsgOnlyAdminDeviceAccess);
                if (!target.at(field::access_known).get<bool>()) {
                    throw NexusError(409, kMsgAccessListHidden);
                }
                const auto member_id = body.at(field::member_node_id).get<std::string>();
                const bool connect = body.at(field::connect).get<bool>();
                const bool see = body.at(field::see).get<bool>() || connect;
                if (member_id == node_id) throw NexusError(403, kMsgOwnAccess);
                const auto member = find_member(devices, member_id);
                if (member.is_null() || member_id == id) throw NexusError(404, kMsgChooseAnotherMember);
                const auto key = member.at(field::management_pubkey).get<std::string>();
                const auto current = permissions_for(target.at(field::access), key);
                if (contains(current, Permission::Admin)) throw NexusError(409, kMsgMemberAdministersDevice);
                set_assignment(id, key, nexus_access::device_permissions(current, see, connect));
                refresh_devices();
            }
            return nexus_access::device_access(devices, id, node_id);
        }
        if (operation == Operation::MembersRole || operation == Operation::MembersPermissions) {
            std::optional<Role> role;
            if (operation == Operation::MembersRole) role = role_from(body.at(field::role).get<std::string>());
            if (!group_admin()) throw NexusError(403, kMsgOnlyGroupAdmin);
            if (id == node_id) throw NexusError(403, role ? kMsgOwnRole : kMsgOwnAccessAskAdmin);
            const auto key = target.at(field::management_pubkey).get<std::string>();
            const bool admin = target.at(field::is_admin).get<bool>();
            json permissions;
            if (role) {
                permissions = nexus_access::role_permissions(*role);
                if (!contains(permissions, Permission::Admin) && target.at(field::is_owner).get<bool>()) throw NexusError(403, kMsgCreatorAdministers);
            } else {
                permissions = nexus_access::group_permissions(body.at(field::permissions), admin);
            }
            set_assignment(group_id, key, permissions);
            refresh_devices();
            return find_member(devices, id);
        }
        throw NexusError(404, kMsgUnknownNetwork);
    }
};

namespace {
// Runs on SDK threads while the SDK holds locks: copy the text, hand it to the server
// log, return. No ln_* call, no exception out.
void sdk_log_line(int level, const char*, const char* message, void*) noexcept {
    try {
        const std::string text = message ? message : "";
        switch (level) {
        case kSdkLogTrace: LOG(TRACE, kSdkLogTag) << text << std::endl; break;
        case kSdkLogDebug: LOG(DEBUG, kSdkLogTag) << text << std::endl; break;
        case kSdkLogInfo: LOG(INFO, kSdkLogTag) << text << std::endl; break;
        case kSdkLogWarn: LOG(WARNING, kSdkLogTag) << text << std::endl; break;
        default: LOG(ERROR, kSdkLogTag) << text << std::endl; break;
        }
    } catch (...) {
    }
}
// Routes the SDK's log to the server log once per process, before the first ln_create:
// LemonadeServer.exe has no console, so lines left on stdout are lost there.
void route_sdk_log() {
    static const bool routed = [] {
        if (ln_set_log_callback(&sdk_log_line, nullptr) == LN_OK) return true;
        LOG(WARNING, kLogTag) << kLogSdkLogNotRouted << std::endl;
        return false;
    }();
    (void)routed;
}
}

NexusManager::NexusManager(const std::string& config_dir,
                           const std::function<void(httplib::Server&)>& install_policy,
                           const std::function<void(httplib::Server&, const std::string&)>& install_api,
                           int mesh_port,
                           nlohmann::ordered_json service_catalog,
                           std::optional<ProcessRole> process_role,
                           const std::function<void(httplib::Server&)>& install_local_api,
                           json route_permissions)
    : data_root_(utils::path_to_utf8(utils::path_from_utf8(config_dir) / kNexusDataDir)), catalog_(std::move(service_catalog)),
      route_permissions_(std::move(route_permissions)),
      role_(process_role ? *process_role : nexus_access::current_process_role()),
      install_api_(install_api), bridge_token_(generate_bridge_token()), selection_port_(mesh_port) {
    route_sdk_log();
    if (!catalog_.is_object()) {
        LOG(INFO, kLogTag) << kLogNoCatalog << std::endl;
    } else if (!nexus_access::route_policy_available()) {
        LOG(INFO, kLogTag) << kLogNoCatalogExport << std::endl;
    }
    // The mesh ingress listener is bound only while a Nexus session runs (see start_ingress_locked).
    register_routes(management_server_, NexusListener::Management);
    if (install_local_api) install_local_api(management_server_);
    install_policy(management_server_);
    management_port_ = management_server_.bind_to_any_port(kLoopbackAddress);
    if (management_port_ < 0) { stop(); throw std::runtime_error(kMsgManagementListenerUnbound); }
    management_thread_ = std::thread([this] { management_server_.listen_after_bind(); });
    management_server_.wait_until_ready();
    std::ifstream input(utils::path_from_utf8(data_root_) / kPreferencesFile);
    auto saved = json::parse(input, nullptr, false);
    if (saved.is_object() && saved.value(field::enabled, false)) {
        std::string error;
        if (!enable(error)) {
            std::lock_guard<std::mutex> lock(mutex_);
            retry_startup_enable_locked(error);
        }
    }
    worker_ = std::thread(&NexusManager::supervise, this);
}

NexusManager::~NexusManager() {
    stop();
    if (!bridge_token_.empty()) {
        OPENSSL_cleanse(bridge_token_.data(), bridge_token_.size());
        bridge_token_.clear();
    }
}

int NexusManager::ingress_port() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ingress_port_;
}

bool NexusManager::start_ingress_locked() {
    if (mesh_server_) return ingress_port_ > 0;
    auto server = std::make_unique<httplib::Server>();
    register_routes(*server, NexusListener::MeshIngress);
    if (install_api_) install_api_(*server, bridge_token_);
    server->set_read_timeout(kMeshListenerReadTimeoutSeconds, 0);
    server->set_write_timeout(kMeshListenerWriteTimeoutSeconds, 0);
    const int port = std::max(server->bind_to_any_port(kLoopbackAddress), 0);
    if (port <= 0) {
        LOG(WARNING, kLogTag) << kLogMeshListenerUnbound << std::endl;
        return false;
    }
    auto* raw = server.get();
    mesh_server_ = std::move(server);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ingress_port_ = port;
    }
    mesh_thread_ = std::thread([raw] { raw->listen_after_bind(); });
    raw->wait_until_ready();
    return true;
}

void NexusManager::stop_ingress_locked() {
    if (mesh_server_) {
        mesh_server_->stop();
    }
    if (mesh_thread_.joinable()) {
        mesh_thread_.join();
    }
    mesh_server_.reset();
    std::lock_guard<std::mutex> lock(mutex_);
    ingress_port_ = 0;
}

void NexusManager::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        wake_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    management_server_.stop();
    if (management_thread_.joinable()) management_thread_.join();
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        session_.reset();
    }
    stop_ingress_locked();
}
NexusManager::json NexusManager::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto result = snapshot_;
    result[field::enabled] = enabled_;
    result[field::controller_url] = nexus_user_key::loopback_url(management_port_);
    result[field::remote_management] = result.value(field::mesh_up, false);
    result[field::available] = true;
    result[field::event_sequence] = event_sequence_;
    if (!active_invite_.is_null()) result[field::active_invite] = {{field::device_name, active_invite_.value(field::device_name, "")}, {field::expires_at, active_invite_.value(field::expires_at, uint64_t{0})}};
    const bool catalog = catalog_.is_object();
    result[field::catalog_version] = catalog ? catalog_.value(field::version, uint64_t{0}) : uint64_t{0};
    result[field::app] = catalog ? json(catalog_.at(field::app)) : json{{field::name, kAppName}, {field::version, LEMON_VERSION_STRING}};
    bool enforced = false;
    enforced = catalog && nexus_access::route_policy_available() && snapshot_.value(field::catalog_error, std::string()).empty();
    // Before the first tree request the SDK verifies the network's key history
    // page by page; on a long history a connect waits on it for several requests.
    {
        std::lock_guard<std::mutex> slot_lock(client_slot_->mutex);
        char* out = nullptr;
        if (client_slot_->client &&
            ln_tier1_progress(static_cast<ln_client_t*>(client_slot_->client), &out) == LN_OK && out) {
            const auto progress = json::parse(out, nullptr, false);
            if (progress.is_object() && progress.value(field::active, false)) {
                const auto total = progress.value(field::pages_total, uint64_t{0});
                const auto done = progress.value(field::pages_done, uint64_t{0});
                result[field::key_check] = {{field::epoch, progress.value(field::epoch, uint64_t{0})},
                                       {field::target_epoch, progress.value(field::target, uint64_t{0})},
                                       {field::page, total > 0 ? std::min(done + 1, total) : done + 1},
                                       {field::pages, total}};
            }
        }
        ln_free(out);
    }
    result[field::route_policy] = enforced ? kRoutePolicyEnforced : kRoutePolicyUnavailable;
    return result;
}
void NexusManager::persist_enabled_locked() {
    const auto root = utils::path_from_utf8(data_root_);
    std::filesystem::create_directories(root);
    const auto temporary = root / (std::string(kPreferencesFile) + kTemporarySuffix);
    std::ofstream output(temporary);
    output << json{{field::enabled, enabled_}}.dump();
    output.close();
    if (!output) throw std::runtime_error(kMsgPreferencesNotSaved);
    std::error_code ec;
    if (!utils::atomic_replace_file(temporary, root / kPreferencesFile, ec)) throw std::runtime_error(kMsgPreferencesNotSaved + (": " + ec.message()));
}
void NexusManager::retry_startup_enable_locked(const std::string& error) {
    enabled_ = true;
    startup_retry_delay_ = startup_retry_at_ ? std::min(startup_retry_delay_ * 2, kRetryDelayMax) : kRetryDelayInitial;
    startup_retry_at_ = std::chrono::steady_clock::now() + startup_retry_delay_;
    update_snapshot_locked({{field::status, nexus_access::name(SessionStatus::Locked)}, {field::locked, true}, {field::mesh_up, false},
        {field::members, json::array()}, {field::error, error}});
    LOG(WARNING, kLogTag) << fill(kLogStartupRetry, {error, std::to_string(startup_retry_delay_.count())}) << std::endl;
}
bool NexusManager::enable(std::string& error) {
    // A new Session discovers the bootstrap server and loads the identity, which is
    // network I/O, so it is built under session_mutex_ alone (every writer of session_
    // holds it) and mutex_ is taken only to publish the result.
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    return enable_locked(error);
}
bool NexusManager::enable_locked(std::string& error) {
    std::unique_ptr<Session> failed;
    try {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) throw std::runtime_error(kMsgShuttingDown);
        }
        std::unique_ptr<Session> fresh;
        if (!session_) {
            start_ingress_locked();
            fresh = std::make_unique<Session>(data_root_, ingress_port_, bridge_token_, management_port_, selection_port_, catalog_, role_, client_slot_);
        }
        const auto snapshot = (fresh ? fresh : session_)->status();
        std::lock_guard<std::mutex> lock(mutex_);
        if (fresh) session_ = std::move(fresh);
        enabled_ = true;
        startup_retry_at_.reset();
        persist_enabled_locked();
        update_snapshot_locked(snapshot);
        return true;
    } catch (const std::exception& e) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!startup_retry_at_) enabled_ = false;
            failed = std::move(session_);
            error = e.what();
            snapshot_[field::error] = error;
        }
        stop_ingress_locked();
        return false;
    }
}
void NexusManager::disable() {
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = false;
        startup_retry_at_.reset();
        session_.reset();
        active_invite_ = nullptr;
        update_snapshot_locked({{field::status, nexus_access::name(SessionStatus::Disabled)}, {field::locked, true}, {field::mesh_up, false},
            {field::members, json::array()}});
        persist_enabled_locked();
    }
    stop_ingress_locked();
}
std::pair<int, NexusManager::json> NexusManager::control(Operation operation, const std::string& method, const std::string& node_id,
                                                       const json& body, const std::string& caller_key) {
    std::lock_guard<std::mutex> session_lock(session_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_ || !session_) return {409, {{field::error, kMsgEnableFirst}}};
    }
    std::pair<int, json> result;
    try { result = {200, session_->request(operation, method, node_id, body, caller_key)}; }
    catch (const NexusError& e) {
        result = {e.status, {{field::error, e.what()}}};
        if (e.retryable) result.second[field::retryable] = true;
    }
    catch (const json::exception&) { result = {400, {{field::error, kMsgInvalidFields}}}; }
    catch (const std::exception& e) { result = {502, {{field::error, e.what()}}}; }
    json snapshot;
    try { snapshot = session_->status(); } catch (...) {}
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot.is_object()) update_snapshot_locked(snapshot);
    return result;
}

void NexusManager::emit_locked(EventType type, const json& data) {
    events_.push_back({{field::sequence, ++event_sequence_}, {field::type, nexus_access::name(type)}, {field::data, data}});
    while (events_.size() > kMaxQueuedEvents) events_.pop_front();
    wake_.notify_all();
}

void NexusManager::update_snapshot_locked(const json& snapshot) {
    if (snapshot.value(field::locked, true) != snapshot_.value(field::locked, true)) {
        emit_locked(EventType::LockChanged, {{field::locked, snapshot.value(field::locked, true)}});
    }
    if (snapshot.value(field::status, "") != snapshot_.value(field::status, "") ||
        snapshot.value(field::mesh_up, false) != snapshot_.value(field::mesh_up, false)) {
        emit_locked(EventType::MeshChanged, {{field::status, snapshot.value(field::status, "")},
                                             {field::mesh_up, snapshot.value(field::mesh_up, false)}});
    }
    const auto previous = snapshot_.value(field::members, json::array());
    const auto next = snapshot.value(field::members, json::array());
    if (snapshot.value(field::mesh_up, false) && snapshot_.value(field::mesh_up, false)) {
        for (const auto& member : next) {
            if (std::none_of(previous.begin(), previous.end(), [&](const json& old) {
                return old.value(field::node_id, "") == member.value(field::node_id, "");
            })) emit_locked(EventType::MemberJoined, member);
        }
        for (const auto& member : previous) {
            if (std::none_of(next.begin(), next.end(), [&](const json& now) {
                return now.value(field::node_id, "") == member.value(field::node_id, "");
            })) emit_locked(EventType::MemberLeft, member);
        }
    }
    snapshot_ = snapshot;
}

void NexusManager::supervise() {
    while (true) {
        std::optional<std::chrono::steady_clock::time_point> retry_at;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!stopping_ && !session_) retry_at = startup_retry_at_;
        }
        if (retry_at && std::chrono::steady_clock::now() >= *retry_at) {
            // Recheck startup_retry_at_ under session_mutex_ so a concurrent disable()
            // cannot be undone by a stale retry timestamp captured above.
            std::lock_guard<std::mutex> session_lock(session_mutex_);
            bool due = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                due = !stopping_ && !session_ && startup_retry_at_ &&
                      std::chrono::steady_clock::now() >= *startup_retry_at_;
            }
            if (due) {
                std::string error;
                if (!enable_locked(error)) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!stopping_ && startup_retry_at_) retry_startup_enable_locked(error);
                }
            }
        }
        {
            std::lock_guard<std::mutex> session_lock(session_mutex_);
            bool active = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                active = enabled_ && session_ && !stopping_;
            }
            if (active) {
                json snapshot;
                std::string error;
                try { session_->poll(); snapshot = session_->status(); }
                catch (const std::exception& e) { error = e.what(); }
                std::lock_guard<std::mutex> lock(mutex_);
                if (snapshot.is_object()) update_snapshot_locked(snapshot);
                else if (!error.empty()) snapshot_[field::error] = error;
            }
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (wake_.wait_for(lock, kSupervisorPeriod, [this] { return stopping_; })) return;
    }
}

void NexusManager::handle(const httplib::Request& req, httplib::Response& res,
                           Operation operation, bool remote, const std::string& controller_url) {
    const auto reply = [&](int code, json body) {
        if (remote && body.is_object()) body.erase(field::controller_url);
        reply_json(res, code, body);
    };
    auto body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
    const std::size_t limit = operation == Operation::AccountAvatar ? kMaxAvatarImageBytes + kAvatarRequestEnvelopeBytes : kMaxRequestBodyBytes;
    if (!body.is_object() || req.body.size() > limit) {
        reply(400, {{field::error, kMsgBoundedJsonObject}});
        return;
    }
    try {
        if (operation == Operation::Status || operation == Operation::JoinStatus) {
            auto current = status();
            if (!controller_url.empty()) current[field::controller_url] = controller_url;
            reply(200, current);
            return;
        }
        if (operation == Operation::RoutePermissions) {
            if (!route_permissions_.is_object()) { reply_error(res, 503, kMsgRoutePermissionsUnavailable); return; }
            auto permissions = route_permissions_;
            const auto current = status();
            permissions[field::route_policy] = current.at(field::route_policy);
            permissions[field::catalog_version] = current.at(field::catalog_version);
            reply(200, permissions);
            return;
        }
        if (operation == Operation::Enable) {
            std::string error;
            if (!enable(error)) { reply(503, {{field::error, error}}); return; }
            reply(200, status());
            return;
        }
        if (operation == Operation::Disable) { disable(); reply(200, status()); return; }
        if (operation == Operation::Events) {
            disable_caching(res);
            std::lock_guard<std::mutex> lock(mutex_);
            uint64_t after = 0;
            if (req.has_param(query::after)) after = std::stoull(req.get_param_value(query::after));
            std::string stream;
            for (const auto& event : events_) {
                if (event.at(field::sequence).get<uint64_t>() <= after) continue;
                stream += sse_frame(event);
            }
            if (req.has_param(query::once) && req.get_param_value(query::once) == kFlagOn) {
                res.set_content(stream.empty() ? std::string(kSseHeartbeat) : stream, kEventStreamContentType);
                return;
            }
            res.set_header(kConnectionHeader, kConnectionKeepAlive);
            res.set_header(kAccelBufferingHeader, kAccelBufferingOff);
            res.set_chunked_content_provider(kEventStreamContentType, [this, after](size_t offset, httplib::DataSink& sink) mutable {
                std::string output;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (offset > 0) wake_.wait_for(lock, kSupervisorPeriod, [&] { return stopping_ || event_sequence_ > after; });
                    if (stopping_) { sink.done(); return false; }
                    for (const auto& event : events_) {
                        const auto sequence = event.at(field::sequence).get<uint64_t>();
                        if (sequence <= after) continue;
                        output += sse_frame(event);
                        after = sequence;
                    }
                }
                if (output.empty()) output = kSseHeartbeat;
                return sink.write(output.data(), output.size());
            });
            return;
        }
        const auto node_id = req.matches.size() > 1 ? req.matches[1].str() : std::string();
        auto result = control(operation, req.method, node_id, body, remote ? req.get_header_value(kPeerKeyHeader) : "");
        if (operation == Operation::PasskeyChallenge && result.first == 200) {
            result.second[field::registration] = req.has_param(query::registration) && req.get_param_value(query::registration) == kFlagOn;
        }
        if ((operation == Operation::AccountDelete && result.first == 200 && result.second.value(field::status, "") == kAccountDeletedStatus) ||
            (operation == Operation::Forget && result.first == 200)) disable();
        std::lock_guard<std::mutex> lock(mutex_);
        if (result.first == 200) {
            if (operation == Operation::Invites) active_invite_ = result.second;
            if (operation == Operation::InvitesCancel || operation == Operation::Lock) active_invite_ = nullptr;
            if (result.second.is_object() && result.second.contains(field::mesh_up)) update_snapshot_locked(result.second);
        }
        reply(result.first, result.second);
    } catch (const std::invalid_argument&) {
        reply(400, {{field::error, kMsgInvalidFields}});
    } catch (const std::exception& e) {
        reply(500, {{field::error, e.what()}});
    }
}

void NexusManager::relay(const httplib::Request& req, httplib::Response& res) {
    uint16_t port = 0;
    {
        std::lock_guard<std::mutex> session_lock(session_mutex_);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!enabled_ || !session_) { reply_error(res, 409, kMsgTurnOnMesh); return; }
        }
        try { port = session_->relay_port(req.matches[1].str()); }
        catch (const NexusError& e) { reply_error(res, e.status, e.what()); return; }
    }
    auto path = req.matches[2].str();
    if (const auto query = req.target.find('?'); query != std::string::npos) path += req.target.substr(query);
    const auto node = req.matches[1].str();
    const auto reopen = [this, node]() -> uint16_t {
        std::lock_guard<std::mutex> session_lock(session_mutex_);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!enabled_ || !session_) return 0;
        }
        try { return session_->reopen_relay_port(node); }
        catch (const std::exception& e) {
            LOG(WARNING, kLogTag) << fill(kLogBridgeReplaceFailed, {node, e.what()}) << std::endl;
            return 0;
        }
    };
    nexus_access::relay_http(port, node, path, req, res, req.get_header_value(nexus_access::kPeerAuthorizationHeader), req.body, reopen);
}

void NexusManager::register_routes(httplib::Server& server, NexusListener listener) {
    const auto dispatch = [this, listener](const httplib::Request& req, httplib::Response& res, Operation operation) {
        const auto access = nexus_access::route_access(listener, req, operation, bridge_token_);
        if (access.first != 0) { reply_error(res, access.first, access.second); return; }
        // A loopback or local-network operator on the public port is told to keep using that
        // port: it is the one port an SSH tunnel, a VM or a container forwards, unlike the
        // ephemeral listener, and the only port a local-network client reaches.
        const bool local = listener != NexusListener::MeshIngress && private_network_address(req.remote_addr);
        const auto controller = listener == NexusListener::Public && local
            ? nexus_user_key::loopback_url(req.local_port) : std::string();
        handle(req, res, operation, !local, controller);
    };
    for (const auto& route : nexus_access::nexus_routes()) {
        auto pattern = std::string(kNexusPrefix) + route.path;
        const auto parameter = pattern.find(kNodeIdParameter);
        if (parameter != std::string::npos) pattern.replace(parameter, kNodeIdParameter.size(), kNodeIdPattern);
        const auto handler = [dispatch, operation = route.operation](const auto& req, auto& res) { dispatch(req, res, operation); };
        if (route.method == HttpMethod::Get) server.Get(pattern, handler);
        else server.Post(pattern, handler);
    }
    const auto relayed = std::string(kNexusPrefix) + kRelayRoutePrefix + kNodeIdPattern + kRelayTailPattern;
    const auto relay_route = [this, listener](const httplib::Request& req, httplib::Response& res) {
        const auto access = nexus_access::route_access(listener, req, Operation::Relay, bridge_token_);
        if (access.first != 0) { reply_error(res, access.first, access.second); return; }
        relay(req, res);
    };
    server.Get(relayed, relay_route);
    server.Post(relayed, relay_route);
}
#else
SdkFailure sdk_failure(int code, const json& reply, int) {
    const auto fallback = fill(kMsgSdkRequestFailed, {std::to_string(code)});
    return {501, reply.is_object() ? reply.value(field::error, fallback) : fallback, false};
}
bool route_policy_available() { return false; }
std::pair<int, std::string> handoff_failure(int) { return {501, "Lemonade Nexus is not enabled in this build"}; }
}

struct NexusManager::Session {};

NexusManager::NexusManager(const std::string& config_dir,
                           const std::function<void(httplib::Server&)>&,
                           const std::function<void(httplib::Server&, const std::string&)>&,
                           int mesh_port,
                           nlohmann::ordered_json service_catalog,
                           std::optional<ProcessRole> process_role,
                           const std::function<void(httplib::Server&)>&,
                           json route_permissions)
    : data_root_(utils::path_to_utf8(utils::path_from_utf8(config_dir) / kNexusDataDir)),
      catalog_(std::move(service_catalog)),
      route_permissions_(std::move(route_permissions)),
      role_(process_role ? *process_role : nexus_access::current_process_role()),
      selection_port_(mesh_port) {}

NexusManager::~NexusManager() = default;
int NexusManager::ingress_port() const { return 0; }
bool NexusManager::start_ingress_locked() { return false; }
void NexusManager::stop_ingress_locked() {}
void NexusManager::stop() {}
NexusManager::json NexusManager::status() const {
    return {{field::status, nexus_access::name(SessionStatus::Disabled)},
            {field::enabled, false},
            {field::locked, true},
            {field::mesh_up, false},
            {field::available, false},
            {field::remote_management, false},
            {field::members, json::array()}};
}
bool NexusManager::enable(std::string& error) {
    error = "Lemonade Nexus is not enabled in this build";
    return false;
}
void NexusManager::disable() {}
void NexusManager::supervise() {}
bool NexusManager::enable_locked(std::string& error) { return enable(error); }
void NexusManager::persist_enabled_locked() {}
void NexusManager::retry_startup_enable_locked(const std::string&) {}
void NexusManager::update_snapshot_locked(const json&) {}
void NexusManager::emit_locked(nexus_access::EventType, const json&) {}
void NexusManager::handle(const httplib::Request&, httplib::Response& res, nexus_access::Operation, bool,
                          const std::string&) {
    reply_error(res, 501, "Lemonade Nexus is not enabled in this build");
}
void NexusManager::relay(const httplib::Request&, httplib::Response& res) {
    reply_error(res, 501, "Lemonade Nexus is not enabled in this build");
}
std::pair<int, NexusManager::json> NexusManager::control(nexus_access::Operation, const std::string&,
                                                         const std::string&, const json&, const std::string&) {
    return {501, {{field::error, "Lemonade Nexus is not enabled in this build"}}};
}
void NexusManager::register_routes(httplib::Server& server, NexusListener listener) {
    for (const auto& route : nexus_access::nexus_routes()) {
        auto pattern = std::string(kNexusPrefix) + route.path;
        const auto parameter = pattern.find(kNodeIdParameter);
        if (parameter != std::string::npos) pattern.replace(parameter, kNodeIdParameter.size(), kNodeIdPattern);
        const auto handler = [this, listener, op = route.operation](const httplib::Request& req, httplib::Response& res) {
            const auto access = nexus_access::route_access(listener, req, op, bridge_token_);
            if (access.first != 0) { reply_error(res, access.first, access.second); return; }
            if (op == Operation::Status) {
                res.status = 200;
                res.set_content(status().dump(), kJsonContentType);
                return;
            }
            reply_error(res, 501, "Lemonade Nexus is not enabled in this build");
        };
        if (route.method == HttpMethod::Get) server.Get(pattern, handler);
        else server.Post(pattern, handler);
    }
    const auto relayed = std::string(kNexusPrefix) + kRelayRoutePrefix + kNodeIdPattern + kRelayTailPattern;
    const auto relay_route = [this, listener](const httplib::Request& req, httplib::Response& res) {
        const auto access = nexus_access::route_access(listener, req, Operation::Relay, bridge_token_);
        if (access.first != 0) { reply_error(res, access.first, access.second); return; }
        reply_error(res, 501, "Lemonade Nexus is not enabled in this build");
    };
    server.Get(relayed, relay_route);
    server.Post(relayed, relay_route);
}
#endif
}
