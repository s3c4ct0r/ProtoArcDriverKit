#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <PreferencePanes/PreferencePanes.h>

#include <math.h>
#include <unistd.h>

static NSString *const AppIdentifier = @"io.local.protoarc.t1plus";
static NSString *const DriverIdentifier = @"io.local.protoarc.t1plus.driver";
static const CGFloat GroupTrailingInset = 10;
static const CGFloat GroupBorderWidth = 1;
static const CGFloat RowHorizontalInset = 14;
static const CGFloat NumberFieldWidth = 48;
static const CGFloat DefaultPaneWidth = 605;
static const CGFloat MinimumSettingsWindowWidth = 320;
static const CGFloat CompactPaneWidth = 320;
static const CGFloat DefaultPaneHeight = 500;
static const CGFloat MinimumPaneHeight = 300;
static const CGFloat SettingsHeaderHeight = 52;
static const CGFloat SettingsSidebarWidth = 260;
static const CGFloat SettingsBottomClearance = 6;

static void AddFullWidth(NSStackView *stack, NSView *view)
{
    [stack addArrangedSubview:view];
    [view.widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
}

typedef NS_ENUM(SInt32, SettingsRequest) {
    SettingsStatus = 0,
    SettingsLoginOff = 3,
    SettingsLoginOn,
    SettingsSetValue,
    SettingsResetSection,
    SettingsReconnect,
    SettingsDebugOff,
    SettingsDebugOn,
    SettingsRestart,
};

typedef NS_ENUM(NSInteger, ProtoArcInputState) {
    ProtoArcInputDisconnected,
    ProtoArcInputConnected,
    ProtoArcInputReinitializing,
    ProtoArcInputAwaitingTouch,
    ProtoArcInputReady,
    ProtoArcInputModeError,
};

static NSURL *InstalledAppURL(void)
{
    NSURL *url = [NSURL fileURLWithPath:@"/Applications/ProtoArc T1 Plus Driver.app" isDirectory:YES];
    if ([[NSBundle bundleWithURL:url].bundleIdentifier isEqualToString:AppIdentifier]) {
        return url;
    }
    return [NSWorkspace.sharedWorkspace URLForApplicationWithBundleIdentifier:AppIdentifier];
}

static NSRect SettingsWindowFrame(NSWindow *paneWindow)
{
    NSRunningApplication *settings = [NSRunningApplication
        runningApplicationsWithBundleIdentifier:@"com.apple.systempreferences"].firstObject;
    NSScreen *primaryScreen = NSScreen.screens.firstObject;
    if (settings == nil || primaryScreen == nil) { return NSZeroRect; }

    NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    const NSRect paneFrame = paneWindow != nil ? paneWindow.frame : NSZeroRect;
    const NSPoint paneTop = NSMakePoint(NSMinX(paneFrame) + 1, NSMaxY(paneFrame) - 1);
    NSRect best = NSZeroRect;
    BOOL bestContainsPane = NO;
    for (NSDictionary *window in windows) {
        if ([window[(__bridge NSString *)kCGWindowOwnerPID] intValue] != settings.processIdentifier ||
            [window[(__bridge NSString *)kCGWindowLayer] intValue] != 0) { continue; }
        NSDictionary *bounds = window[(__bridge NSString *)kCGWindowBounds];
        CGRect windowBounds;
        if (bounds == nil || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds, &windowBounds)) {
            continue;
        }
        // Convert Quartz's top-left screen coordinates to AppKit's bottom-left coordinates.
        const NSRect frame = NSMakeRect(CGRectGetMinX(windowBounds),
                                        NSMaxY(primaryScreen.frame) - CGRectGetMaxY(windowBounds),
                                        CGRectGetWidth(windowBounds), CGRectGetHeight(windowBounds));
        if (NSWidth(frame) < MinimumSettingsWindowWidth) { continue; }
        // The enclosing scroll view can move the embedded pane outside its viewport.
        const BOOL containsPane = paneWindow != nil && NSPointInRect(paneTop, frame);
        if (bestContainsPane && !containsPane) { continue; }
        if (containsPane != bestContainsPane || NSWidth(frame) * NSHeight(frame) > NSWidth(best) * NSHeight(best)) {
            best = frame;
            bestContainsPane = containsPane;
        }
    }
    return best;
}

static CGFloat SettingsViewportWidth(NSRect host)
{
    // The host can reserve a vertical scrollbar before updating the embedded pane.
    const CGFloat scrollbar = [NSScroller scrollerWidthForControlSize:NSControlSizeRegular
                                                         scrollerStyle:NSScrollerStyleLegacy];
    return floor(NSWidth(host) - SettingsSidebarWidth - scrollbar - 2);
}

static ProtoArcInputState TrackpadInputState(void)
{
    NSDictionary *matching = @{
        @"IOProviderClass": @"AppleUserHIDEventService",
        @"IOPropertyMatch": @{
            @"IOUserClass": @"ProtoArcDriver",
            @"IOUserServerName": DriverIdentifier,
            @"VendorID": @1256,
            @"ProductID": @28705,
        },
    };
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       (__bridge_retained CFDictionaryRef)matching);
    if (service == IO_OBJECT_NULL) {
        return ProtoArcInputDisconnected;
    }
    id state = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("ProtoArcInputState"),
                                                                  kCFAllocatorDefault, 0));
    if (![state isKindOfClass:NSString.class]) {
        for (NSString *key in @[@"HIDEventServiceProperties", @"IOUserServiceProperties"]) {
            id properties = CFBridgingRelease(IORegistryEntryCreateCFProperty(
                service, (__bridge CFStringRef)key, kCFAllocatorDefault, 0));
            if ([properties isKindOfClass:NSDictionary.class] && properties[@"ProtoArcInputState"] != nil) {
                state = properties[@"ProtoArcInputState"];
                break;
            }
        }
    }
    IOObjectRelease(service);
    if ([state isEqual:@"reinitializing"]) { return ProtoArcInputReinitializing; }
    if ([state isEqual:@"awaitingTouch"]) { return ProtoArcInputAwaitingTouch; }
    if ([state isEqual:@"ready"]) { return ProtoArcInputReady; }
    if ([state isEqual:@"modeError"]) { return ProtoArcInputModeError; }
    return ProtoArcInputConnected;
}

static NSString *TrackpadInputStatus(ProtoArcInputState state)
{
    switch (state) {
        case ProtoArcInputDisconnected: return @"Ожидаем подключения ProtoArc T1 Plus.";
        case ProtoArcInputReinitializing: return @"Переподключаем ProtoArc T1 Plus…";
        case ProtoArcInputAwaitingTouch: return @"ProtoArc T1 Plus ожидает касания.";
        case ProtoArcInputModeError: return @"Не удалось включить режим трекпада ProtoArc.";
        case ProtoArcInputConnected:
        case ProtoArcInputReady: return @"ProtoArc T1 Plus подключён.";
    }
    return @"Проверяем подключение…";
}

static NSDictionary *RequestSettings(SettingsRequest request, NSDictionary *payload)
{
    NSData *arguments = payload == nil ? nil : [NSJSONSerialization dataWithJSONObject:payload options:0 error:NULL];
    if (payload != nil && arguments == nil) {
        return nil;
    }
    NSString *name = [NSString stringWithFormat:@"%@.settings.%u", AppIdentifier, getuid()];
    CFMessagePortRef port = CFMessagePortCreateRemote(kCFAllocatorDefault, (__bridge CFStringRef)name);
    if (port == NULL) {
        return nil;
    }
    CFDataRef reply = NULL;
    const SInt32 result = CFMessagePortSendRequest(port, request, (__bridge CFDataRef)arguments, 0.3, 0.5,
                                                  kCFRunLoopDefaultMode, &reply);
    CFRelease(port);
    NSData *data = CFBridgingRelease(reply);
    if (result != kCFMessagePortSuccess || data == nil || data.length > 4096) {
        return nil;
    }
    id json = [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];
    return [json isKindOfClass:NSDictionary.class] ? json : nil;
}

@interface ProtoArcFlippedView : NSView
@end

@implementation ProtoArcFlippedView
- (BOOL)isFlipped { return YES; }
@end

@interface ProtoArcVerticalClipView : NSClipView
@end

@implementation ProtoArcVerticalClipView

- (NSRect)constrainBoundsRect:(NSRect)proposedBounds
{
    proposedBounds.origin.x = 0;
    NSRect constrained = [super constrainBoundsRect:proposedBounds];
    constrained.origin.x = 0;
    return constrained;
}

- (void)scrollToPoint:(NSPoint)origin
{
    [super scrollToPoint:NSMakePoint(0, origin.y)];
}

@end

@interface ProtoArcVerticalScrollView : NSScrollView
@end

@implementation ProtoArcVerticalScrollView

- (void)scrollWheel:(NSEvent *)event
{
    if (event.scrollingDeltaY != 0 || event.scrollingDeltaX == 0) {
        [super scrollWheel:event];
    }
}

@end

@interface ProtoArcSettingRow : NSObject
@property (nonatomic, copy) NSDictionary *definition;
@property (nonatomic) NSSwitch *toggle;
@property (nonatomic) NSTextField *number;
@property (nonatomic) NSStepper *stepper;
@end

@implementation ProtoArcSettingRow
@end

@interface ProtoArcPreferencePane : NSPreferencePane <NSTextFieldDelegate>
@property (nonatomic) NSSwitch *loginSwitch;
@property (nonatomic) NSTextField *loginLabel;
@property (nonatomic) NSTextField *trackpadStatus;
@property (nonatomic) NSTextField *settingsStatus;
@property (nonatomic) NSButton *diagnosticsButton;
@property (nonatomic) NSButton *openButton;
@property (nonatomic) NSButton *resetButton;
@property (nonatomic) NSSegmentedControl *sections;
@property (nonatomic) NSScrollView *scrollView;
@property (nonatomic, copy) NSArray<NSDictionary *> *schema;
@property (nonatomic) CGFloat unitColumnWidth;
@property (nonatomic, copy) NSDictionary<NSString *, NSNumber *> *values;
@property (nonatomic) NSMutableDictionary<NSString *, ProtoArcSettingRow *> *visibleRows;
@property (nonatomic) NSTimer *refreshTimer;
@property (nonatomic) dispatch_queue_t requestQueue;
@property (nonatomic) NSUInteger selection;
@property (nonatomic) BOOL requestInFlight;
@property (nonatomic) SettingsRequest pendingRequest;
@property (nonatomic, copy) NSDictionary *pendingPayload;
@property (nonatomic) BOOL attemptedLaunch;
@property (nonatomic) BOOL appStarting;
@property (nonatomic) BOOL settingsAvailable;
@property (nonatomic) BOOL applyingChange;
@property (nonatomic) ProtoArcInputState inputState;
@property (nonatomic) BOOL diagnosticsAvailable;
@property (nonatomic) BOOL debugLogging;
@property (nonatomic) BOOL compactLayout;
@property (nonatomic, copy) NSString *actionError;
@end

@implementation ProtoArcPreferencePane

- (NSView *)loadMainView
{
    const NSRect host = SettingsWindowFrame(nil);
    const CGFloat availableWidth = SettingsViewportWidth(host);
    const CGFloat availableHeight = NSHeight(host) - SettingsHeaderHeight - SettingsBottomClearance;
    const CGFloat width = availableWidth > 0 ? availableWidth : DefaultPaneWidth;
    const CGFloat height = availableHeight >= MinimumPaneHeight ? availableHeight : DefaultPaneHeight;
    NSView *view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    view.clipsToBounds = YES;
    view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.requestQueue = dispatch_queue_create("io.local.protoarc.t1plus.preferences.ipc",
                                               DISPATCH_QUEUE_SERIAL);
    self.schema = [self loadSchema];
    NSDictionary *unitTextAttributes = @{NSFontAttributeName: [NSFont systemFontOfSize:NSFont.smallSystemFontSize]};
    for (NSDictionary *definition in self.schema) {
        NSString *unit = definition[@"unit"];
        if ([unit isKindOfClass:NSString.class] && unit.length > 0) {
            self.unitColumnWidth = MAX(self.unitColumnWidth, ceil([unit sizeWithAttributes:unitTextAttributes].width) + 4);
        }
    }
    self.visibleRows = [NSMutableDictionary dictionary];
    self.loginSwitch = [self makeSwitchWithTitle:@"Запускать при входе" action:@selector(changeLogin:)];
    [self.loginSwitch setContentHuggingPriority:NSLayoutPriorityRequired
                                 forOrientation:NSLayoutConstraintOrientationVertical];

    NSStackView *stack = [NSStackView stackViewWithViews:@[]];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 12;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [view addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:view.leadingAnchor constant:20],
        [stack.trailingAnchor constraintEqualToAnchor:view.trailingAnchor constant:-20],
        [stack.topAnchor constraintEqualToAnchor:view.topAnchor constant:16],
    ]];

    self.trackpadStatus = [NSTextField wrappingLabelWithString:@"Проверяем подключение…"];
    self.trackpadStatus.textColor = NSColor.secondaryLabelColor;
    self.trackpadStatus.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    [self.trackpadStatus setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                                   forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSImage *diagnosticsIcon = [NSImage imageWithSystemSymbolName:@"ellipsis.circle" accessibilityDescription:nil];
    self.diagnosticsButton = [NSButton buttonWithImage:diagnosticsIcon target:self action:@selector(showDiagnosticsMenu:)];
    self.diagnosticsButton.bordered = NO;
    self.diagnosticsButton.toolTip = @"Диагностика ProtoArc";
    [self.diagnosticsButton setAccessibilityLabel:@"Диагностика ProtoArc"];
    self.loginLabel = [NSTextField labelWithString:@"Запускать при входе"];
    self.loginLabel.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    NSView *statusRow = [[NSView alloc] initWithFrame:NSZeroRect];
    for (NSView *item in @[self.trackpadStatus, self.diagnosticsButton, self.loginLabel, self.loginSwitch]) {
        item.translatesAutoresizingMaskIntoConstraints = NO;
        [statusRow addSubview:item];
        [item.centerYAnchor constraintEqualToAnchor:statusRow.centerYAnchor].active = YES;
        [statusRow.heightAnchor constraintGreaterThanOrEqualToAnchor:item.heightAnchor].active = YES;
    }
    AddFullWidth(stack, statusRow);

    self.sections = [NSSegmentedControl segmentedControlWithLabels:@[@"Жесты", @"Указатель и прокрутка", @"Пороги жестов"]
                                                    trackingMode:NSSegmentSwitchTrackingSelectOne target:self
                                                           action:@selector(changeSection:)];
    self.sections.segmentDistribution = NSSegmentDistributionFillProportionally;
    [self.sections setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                              forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.sections.selectedSegment = 0;
    [self.sections setAccessibilityLabel:@"Раздел настроек ProtoArc"];
    [self.sections setToolTip:@"Указатель и прокрутка" forSegment:1];
    [self.sections setToolTip:@"Пороги жестов" forSegment:2];
    AddFullWidth(stack, self.sections);

    self.scrollView = [[ProtoArcVerticalScrollView alloc] initWithFrame:NSZeroRect];
    self.scrollView.contentView = [[ProtoArcVerticalClipView alloc] initWithFrame:NSZeroRect];
    self.scrollView.drawsBackground = NO;
    self.scrollView.borderType = NSNoBorder;
    self.scrollView.hasHorizontalScroller = NO;
    self.scrollView.horizontalScrollElasticity = NSScrollElasticityNone;
    self.scrollView.hasVerticalScroller = YES;
    self.scrollView.autohidesScrollers = YES;
    AddFullWidth(stack, self.scrollView);
    NSLayoutConstraint *statusHeight = [statusRow.heightAnchor constraintEqualToAnchor:self.loginSwitch.heightAnchor];
    statusHeight.priority = NSLayoutPriorityDefaultHigh;
    [NSLayoutConstraint activateConstraints:@[
        statusHeight,
        [self.trackpadStatus.leadingAnchor constraintEqualToAnchor:statusRow.leadingAnchor],
        [self.diagnosticsButton.leadingAnchor constraintEqualToAnchor:self.trackpadStatus.trailingAnchor constant:7],
        [self.diagnosticsButton.trailingAnchor constraintLessThanOrEqualToAnchor:self.loginLabel.leadingAnchor constant:-14],
        [self.loginLabel.trailingAnchor constraintEqualToAnchor:self.loginSwitch.leadingAnchor constant:-7],
        [self.loginSwitch.trailingAnchor constraintEqualToAnchor:self.scrollView.contentView.trailingAnchor
                                                       constant:-(GroupTrailingInset + GroupBorderWidth + RowHorizontalInset)],
    ]];
    [self.scrollView setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationVertical];
    [self.scrollView setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                              forOrientation:NSLayoutConstraintOrientationVertical];
    [self.scrollView.heightAnchor constraintGreaterThanOrEqualToConstant:150].active = YES;

    self.settingsStatus = [NSTextField wrappingLabelWithString:@"Подключаемся к приложению…"];
    self.settingsStatus.textColor = NSColor.secondaryLabelColor;
    self.settingsStatus.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    AddFullWidth(stack, self.settingsStatus);
    NSView *spacer = [[NSView alloc] initWithFrame:NSZeroRect];
    self.openButton = [NSButton buttonWithTitle:@"Открыть ProtoArc" target:self action:@selector(openApp:)];
    self.resetButton = [NSButton buttonWithTitle:@"Сбросить раздел" target:self action:@selector(resetSection:)];
    [self.openButton setAccessibilityLabel:self.openButton.title];
    [self.resetButton setAccessibilityLabel:self.resetButton.title];
    self.resetButton.enabled = NO;
    NSStackView *footer = [NSStackView stackViewWithViews:@[self.openButton, spacer, self.resetButton]];
    footer.alignment = NSLayoutAttributeCenterY;
    footer.spacing = 6;
    footer.translatesAutoresizingMaskIntoConstraints = NO;
    [view addSubview:footer];
    [NSLayoutConstraint activateConstraints:@[
        [footer.leadingAnchor constraintEqualToAnchor:stack.leadingAnchor],
        [footer.trailingAnchor constraintEqualToAnchor:stack.trailingAnchor],
        [footer.bottomAnchor constraintEqualToAnchor:view.bottomAnchor constant:-15],
        [stack.bottomAnchor constraintEqualToAnchor:footer.topAnchor constant:-12],
    ]];

    [self buildSection];
    self.mainView = view;
    [self updateLayoutForWidth:width];
    view.postsFrameChangedNotifications = YES;
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(mainViewFrameChanged:)
                                               name:NSViewFrameDidChangeNotification object:view];
    self.initialKeyView = self.sections;
    self.firstKeyView = self.sections;
    self.lastKeyView = self.resetButton;
    return view;
}

- (void)mainViewFrameChanged:(NSNotification *)notification
{
    NSView *view = notification.object;
    [self updateLayoutForWidth:NSWidth(view.frame)];
}

- (void)updateLayoutForWidth:(CGFloat)width
{
    const BOOL compact = width < CompactPaneWidth;
    if (compact == self.compactLayout) { return; }
    self.compactLayout = compact;
    self.loginLabel.stringValue = compact ? @"Автозапуск" : @"Запускать при входе";
    [self.sections setLabel:compact ? @"Указатель" : @"Указатель и прокрутка" forSegment:1];
    [self.sections setLabel:compact ? @"Пороги" : @"Пороги жестов" forSegment:2];
    self.openButton.title = compact ? @"Открыть" : @"Открыть ProtoArc";
    self.resetButton.title = compact ? @"Сбросить" : @"Сбросить раздел";
}

- (NSArray<NSDictionary *> *)loadSchema
{
    NSURL *url = [self.bundle URLForResource:@"Settings" withExtension:@"plist"];
    NSArray *definitions = url == nil ? nil : [NSArray arrayWithContentsOfURL:url];
    NSMutableArray<NSDictionary *> *schema = [NSMutableArray array];
    for (NSDictionary *definition in definitions) {
        if (![definition isKindOfClass:NSDictionary.class] ||
            ![definition[@"key"] isKindOfClass:NSString.class] ||
            ![definition[@"title"] isKindOfClass:NSString.class] ||
            ![definition[@"group"] isKindOfClass:NSString.class] ||
            ![definition[@"section"] isKindOfClass:NSNumber.class] ||
            ![definition[@"default"] isKindOfClass:NSNumber.class]) {
            continue;
        }
        NSInteger section = [definition[@"section"] integerValue];
        if (section < 0 || section > 2) { continue; }
        if ([definition[@"type"] isEqual:@"toggle"]) {
            [schema addObject:definition];
        } else if ([definition[@"type"] isEqual:@"number"] &&
                   [definition[@"min"] isKindOfClass:NSNumber.class] &&
                   [definition[@"max"] isKindOfClass:NSNumber.class] &&
                   [definition[@"step"] isKindOfClass:NSNumber.class] &&
                   [definition[@"min"] doubleValue] < [definition[@"max"] doubleValue] &&
                   [definition[@"step"] doubleValue] > 0) {
            [schema addObject:definition];
        }
    }
    return schema;
}

- (void)buildSection
{
    [self.visibleRows removeAllObjects];
    NSInteger selected = self.sections.selectedSegment;
    ProtoArcFlippedView *document = [[ProtoArcFlippedView alloc] initWithFrame:NSZeroRect];
    document.translatesAutoresizingMaskIntoConstraints = NO;
    self.scrollView.documentView = document;

    NSStackView *groups = [NSStackView stackViewWithViews:@[]];
    groups.orientation = NSUserInterfaceLayoutOrientationVertical;
    groups.alignment = NSLayoutAttributeLeading;
    groups.spacing = 13;
    groups.translatesAutoresizingMaskIntoConstraints = NO;
    [document addSubview:groups];
    NSClipView *clip = self.scrollView.contentView;
    [NSLayoutConstraint activateConstraints:@[
        [document.leadingAnchor constraintEqualToAnchor:clip.leadingAnchor],
        [document.topAnchor constraintEqualToAnchor:clip.topAnchor],
        [document.widthAnchor constraintEqualToAnchor:clip.widthAnchor],
        [groups.leadingAnchor constraintEqualToAnchor:document.leadingAnchor],
        [groups.trailingAnchor constraintEqualToAnchor:document.trailingAnchor constant:-GroupTrailingInset],
        [groups.topAnchor constraintEqualToAnchor:document.topAnchor constant:2],
        [groups.bottomAnchor constraintEqualToAnchor:document.bottomAnchor constant:-3],
    ]];

    // The first appearance of a group in the bundled schema sets its order.
    NSMutableDictionary<NSString *, NSMutableArray<NSDictionary *> *> *rowsByGroup = [NSMutableDictionary dictionary];
    NSMutableArray<NSString *> *order = [NSMutableArray array];
    for (NSDictionary *definition in self.schema) {
        if ([definition[@"section"] integerValue] != selected) { continue; }
        NSString *group = definition[@"group"];
        if (rowsByGroup[group] == nil) {
            rowsByGroup[group] = [NSMutableArray array];
            [order addObject:group];
        }
        [rowsByGroup[group] addObject:definition];
    }
    for (NSString *group in order) {
        NSStackView *card = [self addGroup:group to:groups];
        for (NSDictionary *definition in rowsByGroup[group]) {
            [self addDefinition:definition to:card];
        }
    }
    [self.scrollView.contentView scrollToPoint:NSZeroPoint];
    [self.scrollView reflectScrolledClipView:self.scrollView.contentView];
    [self refreshControls];
}

- (NSStackView *)addGroup:(NSString *)title to:(NSStackView *)groups
{
    NSTextField *heading = [NSTextField wrappingLabelWithString:title];
    [heading setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                       forOrientation:NSLayoutConstraintOrientationHorizontal];
    heading.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightSemibold];
    heading.textColor = NSColor.secondaryLabelColor;
    NSBox *box = [[NSBox alloc] initWithFrame:NSZeroRect];
    box.boxType = NSBoxCustom;
    box.titlePosition = NSNoTitle;
    box.borderWidth = GroupBorderWidth;
    box.cornerRadius = 8;
    box.borderColor = NSColor.separatorColor;
    box.fillColor = NSColor.controlBackgroundColor;
    box.contentViewMargins = NSZeroSize;

    NSStackView *rows = [NSStackView stackViewWithViews:@[]];
    rows.orientation = NSUserInterfaceLayoutOrientationVertical;
    rows.alignment = NSLayoutAttributeCenterX;
    rows.spacing = 0;
    rows.translatesAutoresizingMaskIntoConstraints = NO;
    [box.contentView addSubview:rows];
    [NSLayoutConstraint activateConstraints:@[
        [rows.leadingAnchor constraintEqualToAnchor:[box.contentView leadingAnchor]],
        [rows.trailingAnchor constraintEqualToAnchor:[box.contentView trailingAnchor]],
        [rows.topAnchor constraintEqualToAnchor:[box.contentView topAnchor]],
        [rows.bottomAnchor constraintEqualToAnchor:[box.contentView bottomAnchor]],
    ]];
    NSStackView *group = [NSStackView stackViewWithViews:@[]];
    group.orientation = NSUserInterfaceLayoutOrientationVertical;
    group.alignment = NSLayoutAttributeLeading;
    group.spacing = 5;
    AddFullWidth(group, heading);
    AddFullWidth(group, box);
    AddFullWidth(groups, group);
    return rows;
}

- (NSSwitch *)makeSwitchWithTitle:(NSString *)title action:(SEL)action
{
    NSSwitch *control = [[NSSwitch alloc] initWithFrame:NSZeroRect];
    control.controlSize = NSControlSizeSmall;
    control.enabled = NO;
    control.target = self;
    control.action = action;
    [control setAccessibilityLabel:title];
    return control;
}

- (void)addDefinition:(NSDictionary *)definition to:(NSStackView *)card
{
    NSString *key = definition[@"key"];
    NSString *title = definition[@"title"];
    NSString *detail = [definition[@"detail"] isKindOfClass:NSString.class] ? definition[@"detail"] : nil;
    ProtoArcSettingRow *row = [ProtoArcSettingRow new];
    row.definition = definition;
    self.visibleRows[key] = row;
    NSView *control;
    if ([definition[@"type"] isEqual:@"toggle"]) {
        row.toggle = [self makeSwitchWithTitle:title action:@selector(changeToggle:)];
        row.toggle.identifier = key;
        control = row.toggle;
    } else {
        const double step = [definition[@"step"] doubleValue];
        row.number = [NSTextField textFieldWithString:@""];
        row.number.controlSize = NSControlSizeSmall;
        row.number.identifier = key;
        row.number.delegate = self;
        row.number.alignment = NSTextAlignmentRight;
        row.number.font = [NSFont monospacedDigitSystemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightRegular];
        [row.number setAccessibilityLabel:title];
        [row.number.widthAnchor constraintEqualToConstant:NumberFieldWidth].active = YES;

        NSNumberFormatter *formatter = [NSNumberFormatter new];
        formatter.numberStyle = NSNumberFormatterDecimalStyle;
        formatter.usesGroupingSeparator = NO;
        NSUInteger fractionDigits = 0;
        for (double scaled = step; fractionDigits < 6 && fabs(scaled - round(scaled)) > 1e-8; scaled *= 10) {
            ++fractionDigits;
        }
        formatter.maximumFractionDigits = fractionDigits;
        row.number.formatter = formatter;

        row.stepper = [[NSStepper alloc] initWithFrame:NSZeroRect];
        row.stepper.controlSize = NSControlSizeSmall;
        row.stepper.identifier = key;
        row.stepper.minValue = [definition[@"min"] doubleValue];
        row.stepper.maxValue = [definition[@"max"] doubleValue];
        row.stepper.increment = step;
        row.stepper.valueWraps = NO;
        row.stepper.autorepeat = NO;
        row.stepper.target = self;
        row.stepper.action = @selector(changeStepper:);
        [row.stepper setAccessibilityLabel:title];

        NSString *unit = [definition[@"unit"] isKindOfClass:NSString.class] ? definition[@"unit"] : nil;
        NSView *unitColumn;
        if (unit.length > 0) {
            NSTextField *units = [NSTextField labelWithString:unit];
            units.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
            units.textColor = NSColor.secondaryLabelColor;
            unitColumn = units;
        } else {
            unitColumn = [[NSView alloc] initWithFrame:NSZeroRect];
        }
        [unitColumn.widthAnchor constraintEqualToConstant:self.unitColumnWidth].active = YES;
        NSStackView *numericControls = [NSStackView stackViewWithViews:@[row.number, unitColumn, row.stepper]];
        numericControls.alignment = NSLayoutAttributeCenterY;
        numericControls.distribution = NSStackViewDistributionFill;
        numericControls.spacing = 4;
        control = numericControls;
    }
    [self addRow:title detail:detail control:control to:card];
}

- (void)addRow:(NSString *)title detail:(NSString *)detail control:(NSView *)control to:(NSStackView *)card
{
    if (card.arrangedSubviews.count != 0) {
        NSBox *line = [[NSBox alloc] initWithFrame:NSZeroRect];
        line.boxType = NSBoxSeparator;
        [card addArrangedSubview:line];
        [line.widthAnchor constraintEqualToAnchor:card.widthAnchor constant:-2 * RowHorizontalInset].active = YES;
    }
    NSTextField *label = [NSTextField wrappingLabelWithString:title];
    [label setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                     forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView *labels = [NSStackView stackViewWithViews:@[]];
    labels.orientation = NSUserInterfaceLayoutOrientationVertical;
    labels.alignment = NSLayoutAttributeLeading;
    labels.spacing = 3;
    AddFullWidth(labels, label);
    if (detail.length > 0) {
        NSTextField *description = [NSTextField wrappingLabelWithString:detail];
        description.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
        description.textColor = NSColor.secondaryLabelColor;
        [description setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                               forOrientation:NSLayoutConstraintOrientationHorizontal];
        AddFullWidth(labels, description);
    }
    [labels setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [control setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [control setContentCompressionResistancePriority:NSLayoutPriorityRequired
                                      forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView *row = [NSStackView stackViewWithViews:@[labels, control]];
    row.alignment = NSLayoutAttributeCenterY;
    row.distribution = NSStackViewDistributionFill;
    row.spacing = 17;
    row.edgeInsets = NSEdgeInsetsMake(8, RowHorizontalInset, 8, RowHorizontalInset);
    [card addArrangedSubview:row];
    [row.widthAnchor constraintEqualToAnchor:card.widthAnchor].active = YES;
    [row.heightAnchor constraintGreaterThanOrEqualToConstant:38].active = YES;
}

- (void)didSelect
{
    ++self.selection;
    self.attemptedLaunch = NO;
    self.appStarting = NO;
    self.requestInFlight = NO;
    self.pendingRequest = SettingsStatus;
    self.pendingPayload = nil;
    self.applyingChange = NO;
    self.diagnosticsAvailable = NO;
    self.actionError = nil;
    [self fitToSettingsWindow];
    [self request:SettingsStatus];
    __weak ProtoArcPreferencePane *weakSelf = self;
    __block NSUInteger refreshCount = 0;
    self.refreshTimer = [NSTimer timerWithTimeInterval:0.25 repeats:YES block:^(__unused NSTimer *timer) {
        ProtoArcPreferencePane *pane = weakSelf;
        [pane fitToSettingsWindow];
        if (++refreshCount == 6) {
            refreshCount = 0;
            [pane request:SettingsStatus];
        }
    }];
    [NSRunLoop.mainRunLoop addTimer:self.refreshTimer forMode:NSRunLoopCommonModes];
}

- (void)fitToSettingsWindow
{
    NSView *view = self.mainView;
    NSWindow *window = view.window;
    if (window == nil || window.contentView != view) { return; }
    const NSRect host = SettingsWindowFrame(window);
    if (NSIsEmptyRect(host)) { return; }
    // The pane's X position can itself change during a scroll in the host.
    const CGFloat availableWidth = SettingsViewportWidth(host);
    const CGFloat availableHeight = floor(NSMaxY(window.frame) - NSMinY(host) - SettingsBottomClearance);
    const CGFloat width = availableWidth > 0 ? availableWidth : NSWidth(view.frame);
    const CGFloat height = availableHeight >= MinimumPaneHeight ? availableHeight : NSHeight(view.frame);
    if (fabs(width - NSWidth(view.frame)) < 1 && fabs(height - NSHeight(view.frame)) < 1) { return; }

    // Resizing the pane's window updates the surface presented by System Settings.
    [self updateLayoutForWidth:width];
    [window setContentSize:NSMakeSize(width, height)];
}

- (void)willUnselect
{
    ++self.selection;
    [self.refreshTimer invalidate];
    self.refreshTimer = nil;
}

- (void)dealloc
{
    [self.refreshTimer invalidate];
}

- (void)request:(SettingsRequest)request
{
    [self request:request payload:nil];
}

- (void)request:(SettingsRequest)request payload:(NSDictionary *)payload
{
    if (request != SettingsStatus) {
        self.actionError = nil;
        self.applyingChange = YES;
        [self refreshControls];
    }
    if (self.requestInFlight) {
        if (request != SettingsStatus) {
            self.pendingRequest = request;
            self.pendingPayload = payload;
        }
        return;
    }
    self.requestInFlight = YES;
    const NSUInteger selection = self.selection;
    __weak ProtoArcPreferencePane *weakSelf = self;
    dispatch_async(self.requestQueue, ^{
        NSDictionary *settings = RequestSettings(request, payload);
        const ProtoArcInputState state = TrackpadInputState();
        dispatch_async(dispatch_get_main_queue(), ^{
            ProtoArcPreferencePane *pane = weakSelf;
            if (pane == nil || pane.selection != selection) {
                return;
            }
            pane.requestInFlight = NO;
            pane.inputState = state;
            pane.trackpadStatus.stringValue = TrackpadInputStatus(state);
            const SettingsRequest pending = pane.pendingRequest;
            NSDictionary *arguments = pane.pendingPayload;
            pane.pendingRequest = SettingsStatus;
            pane.pendingPayload = nil;
            if (pending != SettingsStatus) {
                [pane request:pending payload:arguments];
            } else {
                pane.applyingChange = NO;
                if (request != SettingsStatus && settings == nil) {
                    pane.actionError = @"Не удалось сохранить настройку. Проверьте подключение к ProtoArc.";
                }
                [pane applySettings:settings];
            }
        });
    });
}

- (void)applySettings:(NSDictionary *)settings
{
    NSNumber *permission = settings[@"permission"];
    NSNumber *debugLogging = settings[@"debugLogging"];
    NSString *login = settings[@"login"];
    NSDictionary *values = settings[@"values"];
    const BOOL available = [permission isKindOfClass:NSNumber.class] && [login isKindOfClass:NSString.class] &&
        [values isKindOfClass:NSDictionary.class];
    self.settingsAvailable = available;
    self.diagnosticsAvailable = available && [debugLogging isKindOfClass:NSNumber.class];
    self.debugLogging = self.diagnosticsAvailable && debugLogging.boolValue;
    self.values = available ? values : nil;
    [self refreshControls];
    if (!available) {
        NSURL *url = InstalledAppURL();
        self.openButton.enabled = url != nil;
        NSBundle *app = url != nil ? [NSBundle bundleWithURL:url] : nil;
        if (app == nil) {
            self.settingsStatus.stringValue = @"Установите приложение ProtoArc.";
        } else if ([[app objectForInfoDictionaryKey:@"CFBundleVersion"] integerValue] < 21) {
            self.settingsStatus.stringValue = @"Обновите ProtoArc для управления из этой панели.";
        } else {
            [self startSettingsServiceAtURL:url];
            if (self.actionError.length > 0) {
                self.settingsStatus.stringValue = self.actionError;
            } else {
                self.settingsStatus.stringValue = self.appStarting ? @"Подключаемся к приложению…"
                                                                   : @"Откройте ProtoArc для подключения.";
            }
        }
        return;
    }

    self.appStarting = NO;
    self.openButton.enabled = YES;
    const BOOL loginPending = [login isEqualToString:@"requiresApproval"];
    const BOOL loginRegistered = [login isEqualToString:@"enabled"] || loginPending;
    self.loginSwitch.state = loginRegistered ? NSControlStateValueOn : NSControlStateValueOff;
    NSString *error = settings[@"error"];
    if ([error isKindOfClass:NSString.class] && error.length > 0) {
        self.actionError = error;
    }
    if (self.actionError.length > 0) {
        self.settingsStatus.stringValue = self.actionError;
    } else if (loginPending) {
        self.settingsStatus.stringValue = @"Разрешите автозапуск в разделе «Объекты входа и расширения».";
    } else if (!permission.boolValue) {
        self.settingsStatus.stringValue = @"Для плавных жестов разрешите «Универсальный доступ» в ProtoArc.";
    } else {
        self.settingsStatus.stringValue = @"Изменения вступают в силу со следующего жеста.";
    }
}

- (void)refreshControls
{
    BOOL enabled = self.settingsAvailable && !self.applyingChange;
    self.loginSwitch.enabled = enabled;
    self.resetButton.enabled = enabled && self.visibleRows.count > 0;
    [self.visibleRows enumerateKeysAndObjectsUsingBlock:^(NSString *key, ProtoArcSettingRow *row,
                                                         __unused BOOL *stop) {
        NSNumber *value = self.values[key];
        const BOOL valid = [value isKindOfClass:NSNumber.class] && isfinite(value.doubleValue);
        row.toggle.enabled = enabled && valid;
        row.number.enabled = enabled && valid;
        row.stepper.enabled = enabled && valid;
        if (row.toggle != nil) {
            row.toggle.state = valid && value.boolValue ? NSControlStateValueOn : NSControlStateValueOff;
        } else {
            if (valid) { row.stepper.doubleValue = value.doubleValue; }
            if (row.number.currentEditor == nil) {
                if (valid) { row.number.objectValue = value; }
                else { row.number.stringValue = @""; }
            }
        }
    }];
}

- (void)changeSection:(__unused NSSegmentedControl *)sender
{
    [self.mainView.window makeFirstResponder:self.sections];
    [self buildSection];
}

- (void)changeToggle:(NSSwitch *)sender
{
    if (sender.identifier == nil || self.applyingChange || !self.settingsAvailable) { return; }
    [self request:SettingsSetValue payload:@{
        @"key": sender.identifier, @"value": @(sender.state == NSControlStateValueOn ? 1 : 0),
    }];
}

- (void)changeStepper:(NSStepper *)sender
{
    [self changeNumber:sender.doubleValue forKey:sender.identifier];
}

- (void)controlTextDidEndEditing:(NSNotification *)notification
{
    NSTextField *field = notification.object;
    if ([field.objectValue isKindOfClass:NSNumber.class]) {
        [self changeNumber:field.doubleValue forKey:field.identifier];
    } else {
        [self refreshControls];
    }
}

- (void)changeNumber:(double)number forKey:(NSString *)key
{
    if (key == nil || self.applyingChange || !self.settingsAvailable || !isfinite(number)) { return; }
    ProtoArcSettingRow *row = self.visibleRows[key];
    if (row.number == nil) { return; }
    const double low = row.stepper.minValue, high = row.stepper.maxValue, step = row.stepper.increment;
    const double bounded = fmin(high, fmax(low, number));
    const double value = fmin(high, fmax(low, low + round((bounded - low) / step) * step));
    if (fabs(value - [self.values[key] doubleValue]) < 1e-9) {
        [self refreshControls];
        return;
    }
    [self request:SettingsSetValue payload:@{@"key": key, @"value": @(value)}];
}

- (void)resetSection:(__unused NSButton *)sender
{
    if (self.applyingChange || !self.settingsAvailable) { return; }
    const NSInteger section = self.sections.selectedSegment;
    const NSUInteger selection = self.selection;
    NSString *title = [self.sections labelForSegment:section];
    NSAlert *alert = [NSAlert new];
    alert.messageText = [NSString stringWithFormat:@"Сбросить раздел «%@»?", title];
    alert.informativeText = @"Параметры этого раздела вернутся к значениям по умолчанию.";
    [alert addButtonWithTitle:@"Сбросить"];
    [alert addButtonWithTitle:@"Отмена"];
    __weak ProtoArcPreferencePane *weakSelf = self;
    void (^complete)(NSModalResponse) = ^(NSModalResponse response) {
        ProtoArcPreferencePane *pane = weakSelf;
        if (pane != nil && pane.selection == selection && response == NSAlertFirstButtonReturn) {
            [pane request:SettingsResetSection payload:@{@"section": @(section)}];
        }
    };
    NSWindow *window = self.mainView.window;
    if (window != nil) { [alert beginSheetModalForWindow:window completionHandler:complete]; }
    else { complete([alert runModal]); }
}

- (void)startSettingsServiceAtURL:(NSURL *)url
{
    if (self.attemptedLaunch) {
        return;
    }
    self.attemptedLaunch = YES;
    if ([NSRunningApplication runningApplicationsWithBundleIdentifier:AppIdentifier].count != 0) {
        return;
    }
    self.appStarting = YES;
    NSWorkspaceOpenConfiguration *configuration = [NSWorkspaceOpenConfiguration configuration];
    configuration.activates = NO;
    configuration.createsNewApplicationInstance = NO;
    configuration.arguments = @[@"--preferences-service"];
    const NSUInteger selection = self.selection;
    __weak ProtoArcPreferencePane *weakSelf = self;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:configuration
                                     completionHandler:^(__unused NSRunningApplication *app, NSError *error) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            ProtoArcPreferencePane *pane = weakSelf;
            if (pane == nil || pane.selection != selection) {
                return;
            }
            pane.appStarting = NO;
            if (error != nil) {
                pane.settingsStatus.stringValue = @"Откройте ProtoArc для подключения.";
            }
            [pane request:SettingsStatus];
        });
    }];
}

- (void)changeLogin:(NSSwitch *)sender
{
    [self request:sender.state == NSControlStateValueOn ? SettingsLoginOn : SettingsLoginOff];
}

- (void)showDiagnosticsMenu:(NSButton *)sender
{
    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"Диагностика ProtoArc"];
    menu.autoenablesItems = NO;
    const BOOL available = self.diagnosticsAvailable && !self.applyingChange;
    NSMenuItem *reconnect = [menu addItemWithTitle:@"Переподключить трекпад"
                                           action:@selector(reconnectTrackpad:) keyEquivalent:@""];
    reconnect.target = self;
    reconnect.enabled = available && self.inputState != ProtoArcInputDisconnected &&
        self.inputState != ProtoArcInputReinitializing;
    NSMenuItem *restart = [menu addItemWithTitle:@"Перезапустить ProtoArc"
                                         action:@selector(restartApp:) keyEquivalent:@""];
    restart.target = self;
    restart.enabled = available;
    [menu addItem:NSMenuItem.separatorItem];
    NSMenuItem *debug = [menu addItemWithTitle:@"Журнал отладки"
                                       action:@selector(changeDebugLogging:) keyEquivalent:@""];
    debug.target = self;
    debug.enabled = available;
    debug.state = self.debugLogging ? NSControlStateValueOn : NSControlStateValueOff;
    NSMenuItem *log = [menu addItemWithTitle:@"Показать журнал" action:@selector(showLog:) keyEquivalent:@""];
    log.target = self;
    [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0, NSMinY(sender.bounds)) inView:sender];
}

- (void)reconnectTrackpad:(__unused NSMenuItem *)sender
{
    [self request:SettingsReconnect];
}

- (void)restartApp:(__unused NSMenuItem *)sender
{
    self.attemptedLaunch = YES;
    [self request:SettingsRestart];
}

- (void)changeDebugLogging:(__unused NSMenuItem *)sender
{
    [self request:self.debugLogging ? SettingsDebugOff : SettingsDebugOn];
}

- (void)showLog:(__unused NSMenuItem *)sender
{
    NSWindow *window = self.mainView.window;
    if (window == nil) { return; }
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Журнал ProtoArc за последние 20 минут";
    [alert addButtonWithTitle:@"Закрыть"];
    const CGFloat width = MAX(280, MIN(600, NSWidth(self.mainView.frame) - 48));
    NSScrollView *logView = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, width, 310)];
    logView.hasVerticalScroller = YES;
    logView.autohidesScrollers = YES;
    NSTextView *text = [[NSTextView alloc] initWithFrame:logView.contentView.bounds];
    text.autoresizingMask = NSViewWidthSizable;
    text.editable = NO;
    text.textContainerInset = NSMakeSize(6, 6);
    text.font = [NSFont monospacedSystemFontOfSize:NSFont.smallSystemFontSize weight:NSFontWeightRegular];
    text.string = @"Загружаем записи…";
    logView.documentView = text;
    alert.accessoryView = logView;
    [alert beginSheetModalForWindow:window completionHandler:nil];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSTask *task = [NSTask new];
        task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/log"];
        task.arguments = @[@"show", @"--last", @"20m", @"--info", @"--debug", @"--style", @"compact",
                           @"--predicate", @"subsystem == 'io.local.protoarc.t1plus' OR eventMessage BEGINSWITH 'ProtoArc T1 Plus:'"];
        NSPipe *pipe = [NSPipe pipe];
        task.standardOutput = pipe;
        task.standardError = NSFileHandle.fileHandleWithNullDevice;
        NSString *contents = nil;
        if ([task launchAndReturnError:NULL]) {
            NSData *data = [pipe.fileHandleForReading readDataToEndOfFile];
            [task waitUntilExit];
            if (task.terminationStatus == 0) {
                contents = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            text.string = contents ?: @"Не удалось прочитать системный журнал ProtoArc.";
            [text scrollRangeToVisible:NSMakeRange(text.string.length, 0)];
        });
    });
}

- (void)openApp:(__unused NSButton *)sender
{
    NSURL *url = InstalledAppURL();
    if (url == nil) {
        return;
    }
    NSWorkspaceOpenConfiguration *configuration = [NSWorkspaceOpenConfiguration configuration];
    configuration.activates = YES;
    configuration.createsNewApplicationInstance = NO;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:configuration
                                     completionHandler:nil];
}

@end
