#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <sys/socket.h>
#import <sys/un.h>
#import <unistd.h>
#import <errno.h>
#import <string.h>
#import <stddef.h>

// This tiny foreground application runs only when the owner opens its icon.
// No timers, background service, network listener or SpringBoard injection.
@interface MiosPairController : UIViewController
@property(nonatomic, strong) UILabel *message;
@property(nonatomic, strong) UILabel *code;
@property(nonatomic, strong) UIButton *approve;
@property(nonatomic, strong) UIButton *reject;
@property(nonatomic, strong) UIButton *refresh;
@property(nonatomic, assign) int connection;
@property(nonatomic, assign) BOOL pending;
@end

@implementation MiosPairController

- (void)dealloc {
    if (_connection >= 0) close(_connection);
}

- (void)viewDidLoad {
    [super viewDidLoad];
    _connection = -1;
    self.view.backgroundColor = [UIColor systemBackgroundColor];
    UILabel *heading = [[UILabel alloc] init];
    heading.translatesAutoresizingMaskIntoConstraints = NO;
    heading.text = @"mios Pairing";
    heading.font = [UIFont preferredFontForTextStyle:UIFontTextStyleLargeTitle];
    heading.textAlignment = NSTextAlignmentCenter;
    heading.adjustsFontForContentSizeCategory = YES;

    _message = [[UILabel alloc] init];
    _message.translatesAutoresizingMaskIntoConstraints = NO;
    _message.text = @"On Windows, click Connect, then open this app to approve the pairing request.";
    _message.textAlignment = NSTextAlignmentCenter;
    _message.numberOfLines = 0;
    _message.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];

    _code = [[UILabel alloc] init];
    _code.translatesAutoresizingMaskIntoConstraints = NO;
    _code.textAlignment = NSTextAlignmentCenter;
    _code.numberOfLines = 0;
    _code.font = [UIFont monospacedSystemFontOfSize:22 weight:UIFontWeightSemibold];
    _code.adjustsFontSizeToFitWidth = YES;
    _code.minimumScaleFactor = 0.6;
    _code.accessibilityLabel = @"Pairing verification code";

    _approve = [UIButton buttonWithType:UIButtonTypeSystem];
    _approve.translatesAutoresizingMaskIntoConstraints = NO;
    [_approve setTitle:@"Approve" forState:UIControlStateNormal];
    [_approve addTarget:self action:@selector(approveTapped) forControlEvents:UIControlEventTouchUpInside];
    _approve.enabled = NO;

    _reject = [UIButton buttonWithType:UIButtonTypeSystem];
    _reject.translatesAutoresizingMaskIntoConstraints = NO;
    [_reject setTitle:@"Reject" forState:UIControlStateNormal];
    [_reject addTarget:self action:@selector(rejectTapped) forControlEvents:UIControlEventTouchUpInside];
    _reject.enabled = NO;

    _refresh = [UIButton buttonWithType:UIButtonTypeSystem];
    _refresh.translatesAutoresizingMaskIntoConstraints = NO;
    [_refresh setTitle:@"Check for pairing request" forState:UIControlStateNormal];
    [_refresh addTarget:self action:@selector(checkTapped) forControlEvents:UIControlEventTouchUpInside];

    UIStackView *actions = [[UIStackView alloc] initWithArrangedSubviews:@[_reject, _approve]];
    actions.translatesAutoresizingMaskIntoConstraints = NO;
    actions.axis = UILayoutConstraintAxisHorizontal;
    actions.distribution = UIStackViewDistributionFillEqually;
    actions.spacing = 12;
    UIStackView *layout = [[UIStackView alloc] initWithArrangedSubviews:@[heading, _message, _code, actions, _refresh]];
    layout.translatesAutoresizingMaskIntoConstraints = NO;
    layout.axis = UILayoutConstraintAxisVertical;
    layout.spacing = 24;
    [self.view addSubview:layout];
    [NSLayoutConstraint activateConstraints:@[
        [layout.centerXAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.centerXAnchor],
        [layout.centerYAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.centerYAnchor],
        [layout.widthAnchor constraintLessThanOrEqualToConstant:520],
        [layout.leadingAnchor constraintGreaterThanOrEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor constant:20],
        [layout.trailingAnchor constraintLessThanOrEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor constant:-20]
    ]];
    [self checkTapped];
}

- (NSString *)socketPath {
    NSString *bundle = NSBundle.mainBundle.bundlePath;
    // RootHide installs the app at <jbroot>/Applications/MiosPair.app.
    NSString *symlink = [bundle stringByAppendingPathComponent:@".jbroot"];
    BOOL isDirectory = NO;
    NSString *bootstrap = nil;
    if ([NSFileManager.defaultManager fileExistsAtPath:symlink isDirectory:&isDirectory] && isDirectory) {
        bootstrap = [symlink stringByResolvingSymlinksInPath];
    } else {
        bootstrap = [[bundle stringByDeletingLastPathComponent] stringByDeletingLastPathComponent];
    }
    return [bootstrap stringByAppendingPathComponent:@"var/mp/s"];
}

- (void)display:(NSString *)status {
    _message.text = status;
}

- (void)checkTapped {
    if (_pending) return;
    _pending = YES;
    _refresh.enabled = NO;
    _approve.enabled = NO;
    _reject.enabled = NO;
    _code.text = @"";
    [self display:@"Checking for a pending pairing request…"];
    NSString *path = [self socketPath];
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        BOOL connected = NO;
        char received[40] = {0};
        int noSignal = 1;
        if (fd >= 0 && setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal)) == 0) {
            struct sockaddr_un address = {0};
            address.sun_family = AF_UNIX;
            const char *source = path.fileSystemRepresentation;
            size_t length = strlen(source);
            if (length < sizeof(address.sun_path)) {
                memcpy(address.sun_path, source, length + 1);
                address.sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) + length + 1);
                struct timeval deadline = {3, 0};
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline));
                connected = connect(fd, (struct sockaddr *)&address, address.sun_len) == 0;
                if (connected) {
                    size_t pos = 0;
                    while (pos < sizeof(received)) {
                        ssize_t n = recv(fd, received + pos, sizeof(received) - pos, 0);
                        if (n <= 0) { connected = NO; break; }
                        pos += (size_t)n;
                    }
                    if (received[35] != 0 || received[36] != 0 || received[37] != 0 || received[38] != 0 || received[39] != 0) connected = NO;
                    for (unsigned i = 0; connected && i < 35; ++i) {
                        char c = received[i];
                        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || ((i == 8 || i == 17 || i == 26) && c == '-'))) connected = NO;
                    }
                }
            }
        }
        if (!connected && fd >= 0) { close(fd); fd = -1; }
        NSString *verificationCode = connected ? [NSString stringWithUTF8String:received] : nil;
        dispatch_async(dispatch_get_main_queue(), ^{
            MiosPairController *owner = weakSelf;
            if (!owner) { if (fd >= 0) close(fd); return; }
            owner.pending = NO;
            owner.refresh.enabled = YES;
            if (!connected) {
                [owner display:@"No pending pairing request. In Windows, click Connect, then tap Check again. Make sure the device mios service is running."];
                return;
            }
            if (owner.connection >= 0) close(owner.connection);
            owner.connection = fd;
            owner.code.text = verificationCode;
            [owner display:@"Compare EVERY character with the code displayed by mios on Windows. Only approve if they match and you initiated pairing."];
            owner.approve.enabled = YES;
            owner.reject.enabled = YES;
        });
    });
}

- (void)approveTapped { [self decide:YES]; }
- (void)rejectTapped { [self decide:NO]; }

- (void)decide:(BOOL)approve {
    if (_connection < 0) return;
    _approve.enabled = _reject.enabled = NO;
    int fd = _connection;
    _connection = -1;
    [self display:approve ? @"Waiting for Windows to confirm the same code…" : @"Pairing rejected."];
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint8_t choice = approve ? 1 : 0;
        BOOL success = send(fd, &choice, 1, 0) == 1;
        uint8_t result = 0;
        if (success && approve) {
            struct timeval deadline = {45, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline));
            success = recv(fd, &result, 1, 0) == 1 && result == 1;
        }
        close(fd);
        dispatch_async(dispatch_get_main_queue(), ^{
            MiosPairController *owner = weakSelf;
            if (!owner) return;
            [owner display:!approve ? @"Pairing rejected. You may close this app." : success ? @"Paired successfully. You may close this app and use mios normally." : @"Pairing was not completed. Confirm the code on Windows and try connecting again."];
            owner.code.text = @"";
        });
    });
}
@end

@interface MiosApp : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation MiosApp
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    (void)application; (void)options;
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [[MiosPairController alloc] init];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(MiosApp.class)); }
}
