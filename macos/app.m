#import <AppKit/AppKit.h>
#import <Security/Security.h>

extern char *rephrase_request(int provider, int tone, int count, const char *sentence);
extern void rephrase_free_request(char *request);
extern const char *rephrase_limit_message(int provider, int status, const char *code, const char *type);

static NSString *const Service = @"com.thewritingapp.rephrase";
static NSString *const ProviderPreference = @"Provider";
static NSString *const TonePreference = @"Tone";
static NSString *const CountPreference = @"VariationCount";

static NSString *ProviderName(NSInteger provider) {
    return provider == 0 ? @"OpenAI" : @"Claude";
}

static NSDictionary *KeyQuery(NSInteger provider) {
    return @{
        (__bridge NSString *)kSecClass: (__bridge NSString *)kSecClassGenericPassword,
        (__bridge NSString *)kSecAttrService: Service,
        (__bridge NSString *)kSecAttrAccount: ProviderName(provider),
    };
}

static NSString *ReadKey(NSInteger provider, OSStatus *status) {
    NSMutableDictionary *query = [KeyQuery(provider) mutableCopy];
    query[(__bridge NSString *)kSecReturnData] = @YES;
    CFTypeRef result = NULL;
    *status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &result);
    if (*status != errSecSuccess) return nil;
    NSData *data = CFBridgingRelease(result);
    return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}

static OSStatus SaveKey(NSInteger provider, NSString *key) {
    NSDictionary *query = KeyQuery(provider);
    NSData *data = [key dataUsingEncoding:NSUTF8StringEncoding];
    NSDictionary *value = @{(__bridge NSString *)kSecValueData: data};
    OSStatus status = SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)value);
    if (status == errSecItemNotFound) {
        NSMutableDictionary *item = [query mutableCopy];
        [item addEntriesFromDictionary:value];
        status = SecItemAdd((__bridge CFDictionaryRef)item, NULL);
    }
    return status;
}

static NSString *Trim(NSString *text) {
    return [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

static NSData *RequestBody(NSInteger provider, NSInteger tone, NSInteger count, NSString *sentence) {
    const char *source = sentence.UTF8String;
    if (!source || strlen(source) != [sentence lengthOfBytesUsingEncoding:NSUTF8StringEncoding]) return nil;
    char *request = rephrase_request((int)provider, (int)tone, (int)count, source);
    if (!request) return nil;
    NSData *body = [NSData dataWithBytes:request length:strlen(request)];
    rephrase_free_request(request);
    return body;
}

static id ParseJSON(NSData *data) {
    return data.length ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
}

static NSArray<NSString *> *ReadRewrites(NSData *data, NSInteger provider, NSUInteger count) {
    id response = ParseJSON(data);
    if (![response isKindOfClass:NSDictionary.class]) return nil;

    NSArray *content;
    NSString *textType;
    if (provider == 0) {
        if (![response[@"status"] isEqual:@"completed"]) return nil;
        id output = response[@"output"];
        if (![output isKindOfClass:NSArray.class]) return nil;
        NSMutableArray *messageContent = [NSMutableArray array];
        for (id item in output) {
            if ([item isKindOfClass:NSDictionary.class] && [item[@"type"] isEqual:@"message"] &&
                [item[@"content"] isKindOfClass:NSArray.class]) {
                [messageContent addObjectsFromArray:item[@"content"]];
            }
        }
        content = messageContent;
        textType = @"output_text";
    } else {
        if (![response[@"stop_reason"] isEqual:@"end_turn"]) return nil;
        content = response[@"content"];
        textType = @"text";
    }
    if (![content isKindOfClass:NSArray.class]) return nil;

    NSMutableString *json = [NSMutableString string];
    for (id block in content) {
        if ([block isKindOfClass:NSDictionary.class] && [block[@"type"] isEqual:textType] &&
            [block[@"text"] isKindOfClass:NSString.class]) {
            [json appendString:block[@"text"]];
        }
    }
    id result = ParseJSON([json dataUsingEncoding:NSUTF8StringEncoding]);
    if (![result isKindOfClass:NSDictionary.class]) return nil;
    id rewrites = result[@"rewrites"];
    if (![rewrites isKindOfClass:NSArray.class] || [rewrites count] != count) return nil;

    NSMutableArray<NSString *> *values = [NSMutableArray arrayWithCapacity:count];
    NSMutableSet<NSString *> *seen = [NSMutableSet setWithCapacity:count];
    for (id item in rewrites) {
        if (![item isKindOfClass:NSString.class]) return nil;
        NSString *value = Trim(item);
        NSString *comparison = value.lowercaseString;
        if (!value.length || [seen containsObject:comparison]) return nil;
        [values addObject:value];
        [seen addObject:comparison];
    }
    return values;
}

static NSString *RequestError(NSInteger code, NSError *error, NSInteger index, NSData *data) {
    NSString *provider = ProviderName(index);
    if (error.code == NSURLErrorTimedOut) return @"The request timed out. Try again.";
    if (error) return [NSString stringWithFormat:@"Couldn’t reach %@. Check your connection and try again.", provider];
    if (code == 402 || code == 429) {
        id payload = ParseJSON(data);
        id detail = [payload isKindOfClass:NSDictionary.class] ? payload[@"error"] : nil;
        NSDictionary *fields = [detail isKindOfClass:NSDictionary.class] ? detail : nil;
        NSString *errorCode = [fields[@"code"] isKindOfClass:NSString.class] ? fields[@"code"] : nil;
        NSString *errorType = [fields[@"type"] isKindOfClass:NSString.class] ? fields[@"type"] : nil;
        const char *message = rephrase_limit_message((int)index, (int)code, errorCode.UTF8String, errorType.UTF8String);
        if (message) return [NSString stringWithUTF8String:message];
    }
    switch (code) {
        case 401:
        case 403: return [NSString stringWithFormat:@"%@ denied access. Check your API key and permissions in Settings.", provider];
        default: return [NSString stringWithFormat:@"%@ returned an error (HTTP %ld).", provider, (long)code];
    }
}

static NSTextField *Label(NSString *text, CGFloat size, NSFontWeight weight) {
    NSTextField *label = [NSTextField labelWithString:text];
    label.font = [NSFont systemFontOfSize:size weight:weight];
    return label;
}

static NSStackView *Row(NSArray<NSView *> *views, CGFloat spacing) {
    NSStackView *row = [NSStackView stackViewWithViews:views];
    row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row.alignment = NSLayoutAttributeCenterY;
    row.spacing = spacing;
    return row;
}

static NSPopUpButton *Choices(NSArray<NSString *> *items) {
    NSPopUpButton *popup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    [popup addItemsWithTitles:items];
    return popup;
}

static NSView *Spacer(void) {
    NSView *view = [[NSView alloc] init];
    [view setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    return view;
}

@interface ResultDocumentView : NSView
@end

@implementation ResultDocumentView
- (BOOL)isFlipped {
    return YES;
}
@end

@interface RephraseApp : NSObject <NSApplicationDelegate, NSTextViewDelegate, NSWindowDelegate, NSURLSessionTaskDelegate>
@property NSWindow *window;
@property NSPanel *settings;
@property NSTextView *editor;
@property NSTextField *placeholder;
@property NSLayoutConstraint *editorHeight;
@property NSSegmentedControl *tones;
@property NSButton *rewrite;
@property NSTextField *status;
@property NSProgressIndicator *progress;
@property NSScrollView *resultScroll;
@property NSStackView *results;
@property NSArray<NSString *> *rewrites;
@property NSMutableArray<NSButton *> *resultButtons;
@property NSMutableArray<NSLayoutConstraint *> *resultHeights;
@property NSURLSession *session;
@property BOOL inFlight;
@property NSPopUpButton *providerMenu;
@property NSPopUpButton *countMenu;
@property NSArray<NSSecureTextField *> *keyFields;
@property NSTextField *settingsStatus;
@end

@implementation RephraseApp

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    [NSUserDefaults.standardUserDefaults registerDefaults:@{ProviderPreference: @0, TonePreference: @0, CountPreference: @4}];

    NSMenu *menu = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [menu addItem:appItem];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"Rephrase"];
    NSMenuItem *settingsItem = [appMenu addItemWithTitle:@"Settings…" action:@selector(showSettings:) keyEquivalent:@","];
    settingsItem.target = self;
    [appMenu addItem:NSMenuItem.separatorItem];
    [appMenu addItemWithTitle:@"Quit Rephrase" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    NSMenuItem *editItem = [[NSMenuItem alloc] init];
    [menu addItem:editItem];
    NSMenu *edit = [[NSMenu alloc] initWithTitle:@"Edit"];
    [edit addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [edit addItem:NSMenuItem.separatorItem];
    [edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = edit;
    NSApp.mainMenu = menu;

    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 660, 560)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"Rephrase";
    self.window.contentMinSize = NSMakeSize(540, 435);
    self.window.delegate = self;

    NSView *root = self.window.contentView;
    NSTextField *sourceLabel = Label(@"Original", 21, NSFontWeightSemibold);
    NSButton *settingsButton = [NSButton buttonWithTitle:@"Settings…" target:self action:@selector(showSettings:)];
    NSStackView *header = Row(@[sourceLabel, Spacer(), settingsButton], 10);

    NSScrollView *input = [NSTextView scrollableTextView];
    input.borderType = NSBezelBorder;
    input.autohidesScrollers = YES;
    input.hasVerticalScroller = YES;
    self.editor = (NSTextView *)input.documentView;
    self.editor.richText = NO;
    self.editor.importsGraphics = NO;
    self.editor.allowsUndo = YES;
    self.editor.automaticQuoteSubstitutionEnabled = NO;
    self.editor.automaticDashSubstitutionEnabled = NO;
    self.editor.font = [NSFont systemFontOfSize:16];
    self.editor.textContainerInset = NSMakeSize(10, 8);
    self.editor.delegate = self;
    self.editor.accessibilityLabel = @"Original";
    self.placeholder = Label(@"Type or paste a sentence", 16, NSFontWeightRegular);
    self.placeholder.textColor = NSColor.placeholderTextColor;
    self.placeholder.translatesAutoresizingMaskIntoConstraints = NO;
    [self.placeholder setAccessibilityElement:NO];
    [self.editor addSubview:self.placeholder];
    self.editorHeight = [input.heightAnchor constraintEqualToConstant:38];
    [NSLayoutConstraint activateConstraints:@[
        [self.placeholder.leadingAnchor constraintEqualToAnchor:self.editor.leadingAnchor constant:15],
        [self.placeholder.topAnchor constraintEqualToAnchor:self.editor.topAnchor constant:8],
        self.editorHeight,
    ]];

    self.tones = [NSSegmentedControl segmentedControlWithLabels:@[@"Natural", @"Formal", @"Casual", @"Academic", @"Concise", @"Friendly"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(changeTone:)];
    NSInteger savedTone = [NSUserDefaults.standardUserDefaults integerForKey:TonePreference];
    self.tones.selectedSegment = savedTone >= 0 && savedTone < self.tones.segmentCount ? savedTone : 0;
    [self.tones setToolTip:@"Formal or official writing" forSegment:1];
    [self.tones setToolTip:@"Academic or essay writing" forSegment:3];
    self.tones.accessibilityLabel = @"Tone";
    self.rewrite = [NSButton buttonWithTitle:@"Rephrase" target:self action:@selector(startRewrite:)];
    self.rewrite.hasDestructiveAction = NO;
    self.rewrite.bezelColor = NSColor.controlAccentColor;
    self.rewrite.keyEquivalent = @"\r";
    self.rewrite.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    self.rewrite.enabled = NO;
    self.progress = [[NSProgressIndicator alloc] init];
    self.progress.style = NSProgressIndicatorStyleSpinning;
    self.progress.controlSize = NSControlSizeSmall;
    self.progress.displayedWhenStopped = NO;
    [self.progress.widthAnchor constraintEqualToConstant:18].active = YES;
    [self.progress.heightAnchor constraintEqualToConstant:18].active = YES;
    NSStackView *actions = Row(@[self.tones, Spacer(), self.progress, self.rewrite], 10);

    NSTextField *resultsTitle = Label(@"Rewrites", 18, NSFontWeightSemibold);
    self.status = Label(@"", 12, NSFontWeightRegular);
    self.status.textColor = NSColor.secondaryLabelColor;
    self.status.lineBreakMode = NSLineBreakByWordWrapping;
    self.status.maximumNumberOfLines = 2;
    [self.status setContentHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationVertical];

    self.resultScroll = [[NSScrollView alloc] init];
    self.resultScroll.hasVerticalScroller = YES;
    self.resultScroll.autohidesScrollers = YES;
    self.resultScroll.drawsBackground = NO;
    NSView *document = [[ResultDocumentView alloc] init];
    document.translatesAutoresizingMaskIntoConstraints = NO;
    self.resultScroll.documentView = document;
    self.results = [[NSStackView alloc] init];
    self.results.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.results.alignment = NSLayoutAttributeLeading;
    self.results.spacing = 8;
    self.results.translatesAutoresizingMaskIntoConstraints = NO;
    [document addSubview:self.results];
    self.resultButtons = [NSMutableArray array];
    self.resultHeights = [NSMutableArray array];
    [NSLayoutConstraint activateConstraints:@[
        [document.widthAnchor constraintEqualToAnchor:self.resultScroll.contentView.widthAnchor],
        [self.results.topAnchor constraintEqualToAnchor:document.topAnchor],
        [self.results.bottomAnchor constraintEqualToAnchor:document.bottomAnchor],
        [self.results.leadingAnchor constraintEqualToAnchor:document.leadingAnchor],
        [self.results.trailingAnchor constraintEqualToAnchor:document.trailingAnchor constant:-4],
        [self.resultScroll.heightAnchor constraintGreaterThanOrEqualToConstant:75],
    ]];

    NSArray<NSView *> *sections = @[header, input, actions, resultsTitle, self.status, self.resultScroll];
    NSArray<NSNumber *> *gaps = @[@14, @12, @25, @5, @12];
    [sections enumerateObjectsUsingBlock:^(NSView *view, NSUInteger index, BOOL *stop) {
        (void)stop;
        view.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:view];
        [view.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:24].active = YES;
        [view.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-24].active = YES;
        NSLayoutYAxisAnchor *previous = index ? sections[index - 1].bottomAnchor : root.topAnchor;
        [view.topAnchor constraintEqualToAnchor:previous constant:index ? gaps[index - 1].doubleValue : 20].active = YES;
    }];
    [self.resultScroll.bottomAnchor constraintEqualToAnchor:root.bottomAnchor constant:-20].active = YES;
    [self.status.heightAnchor constraintGreaterThanOrEqualToConstant:17].active = YES;
    [self presentResults:@[]];
    [self showReadyStatus];

    NSURLSessionConfiguration *configuration = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    configuration.timeoutIntervalForRequest = 45;
    configuration.timeoutIntervalForResource = 65;
    configuration.HTTPCookieStorage = nil;
    configuration.URLCache = nil;
    self.session = [NSURLSession sessionWithConfiguration:configuration delegate:self delegateQueue:nil];

    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [self.window makeFirstResponder:self.editor];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return YES;
}

- (NSInteger)provider {
    return [NSUserDefaults.standardUserDefaults integerForKey:ProviderPreference] == 1 ? 1 : 0;
}

- (NSInteger)count {
    return MAX(1, MIN(10, [NSUserDefaults.standardUserDefaults integerForKey:CountPreference]));
}

- (void)showReadyStatus {
    self.status.stringValue = [NSString stringWithFormat:@"%@ · %ld %@", ProviderName(self.provider),
        (long)self.count, self.count == 1 ? @"rewrite" : @"rewrites"];
}

- (void)textDidChange:(NSNotification *)notification {
    (void)notification;
    self.placeholder.hidden = self.editor.string.length > 0;
    self.rewrite.enabled = !self.inFlight && Trim(self.editor.string).length > 0;
    [self resizeEditor];
}

- (void)resizeEditor {
    NSLayoutManager *layout = self.editor.layoutManager;
    NSTextContainer *container = self.editor.textContainer;
    [layout ensureLayoutForTextContainer:container];
    CGFloat textHeight = NSMaxY([layout usedRectForTextContainer:container]);
    if (layout.extraLineFragmentTextContainer == container) {
        textHeight = MAX(textHeight, NSMaxY(layout.extraLineFragmentRect));
    }
    CGFloat height = MIN(150, MAX(38, ceil(textHeight + 2 * self.editor.textContainerInset.height + 4)));
    if (height != self.editorHeight.constant) {
        self.editorHeight.constant = height;
        [self.window.contentView layoutSubtreeIfNeeded];
    }
}

- (void)changeTone:(id)sender {
    (void)sender;
    [NSUserDefaults.standardUserDefaults setInteger:self.tones.selectedSegment forKey:TonePreference];
}

- (void)startRewrite:(id)sender {
    (void)sender;
    if (self.inFlight) return;
    NSString *sentence = Trim(self.editor.string);
    if (!sentence.length) return;
    NSInteger provider = self.provider;
    NSInteger count = self.count;
    NSData *body = RequestBody(provider, self.tones.selectedSegment, count, sentence);
    if (!body) {
        self.status.stringValue = @"Use plain text up to 16,000 UTF-8 bytes.";
        return;
    }

    OSStatus keyStatus;
    NSString *key = ReadKey(provider, &keyStatus);
    if (!key.length) {
        self.status.stringValue = keyStatus == errSecItemNotFound
            ? [NSString stringWithFormat:@"Add your %@ API key in Settings.", ProviderName(provider)]
            : @"Rephrase couldn’t read your API key from Keychain.";
        return;
    }

    NSString *endpoint = provider == 0 ? @"https://api.openai.com/v1/responses" : @"https://api.anthropic.com/v1/messages";
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:endpoint]];
    request.HTTPMethod = @"POST";
    request.HTTPBody = body;
    [request setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    if (provider == 0) {
        [request setValue:[@"Bearer " stringByAppendingString:key] forHTTPHeaderField:@"Authorization"];
    } else {
        [request setValue:key forHTTPHeaderField:@"x-api-key"];
        [request setValue:@"2023-06-01" forHTTPHeaderField:@"anthropic-version"];
    }

    self.rewrite.enabled = NO;
    self.inFlight = YES;
    [self.progress startAnimation:nil];
    [self presentResults:@[]];
    self.status.stringValue = [NSString stringWithFormat:@"Rephrasing with %@…", ProviderName(provider)];

    NSURLSessionDataTask *task = [self.session dataTaskWithRequest:request completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        NSInteger code = [response isKindOfClass:NSHTTPURLResponse.class] ? [(NSHTTPURLResponse *)response statusCode] : 0;
        NSArray<NSString *> *values = nil;
        NSString *message;
        if (error || code < 200 || code >= 300) {
            message = RequestError(code, error, provider, data);
        } else {
            values = ReadRewrites(data, provider, (NSUInteger)count);
            message = values ? @"Click a rewrite to copy it." : @"The provider didn’t return the requested set of distinct rewrites. Try again.";
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            [self.progress stopAnimation:nil];
            self.inFlight = NO;
            self.rewrite.enabled = Trim(self.editor.string).length > 0;
            [self presentResults:values ?: @[]];
            self.status.stringValue = message;
        });
    }];
    [task resume];
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completionHandler {
    (void)session;
    (void)task;
    (void)response;
    (void)request;
    completionHandler(nil);
}

- (void)presentResults:(NSArray<NSString *> *)rewrites {
    self.rewrites = rewrites;
    for (NSView *view in self.results.arrangedSubviews.copy) {
        [self.results removeArrangedSubview:view];
        [view removeFromSuperview];
    }
    [self.resultButtons removeAllObjects];
    [self.resultHeights removeAllObjects];

    [rewrites enumerateObjectsUsingBlock:^(NSString *rewrite, NSUInteger index, BOOL *stop) {
        (void)stop;
        NSButton *button = [NSButton buttonWithTitle:rewrite target:self action:@selector(copyRewrite:)];
        button.tag = (NSInteger)index;
        button.bezelStyle = NSBezelStyleRegularSquare;
        button.font = [NSFont systemFontOfSize:14];
        button.alignment = NSTextAlignmentLeft;
        button.lineBreakMode = NSLineBreakByWordWrapping;
        [(NSButtonCell *)button.cell setWraps:YES];
        button.toolTip = @"Copy rewrite";
        button.accessibilityHelp = @"Copies this rewrite to the clipboard.";
        [self.results addArrangedSubview:button];
        [button.widthAnchor constraintEqualToAnchor:self.results.widthAnchor].active = YES;
        NSLayoutConstraint *height = [button.heightAnchor constraintEqualToConstant:44];
        height.active = YES;
        [self.resultButtons addObject:button];
        [self.resultHeights addObject:height];
    }];
    [self resizeResultRows];
    [self.resultScroll.contentView scrollToPoint:NSZeroPoint];
    [self.resultScroll reflectScrolledClipView:self.resultScroll.contentView];
}

- (void)windowDidResize:(NSNotification *)notification {
    (void)notification;
    [self.window.contentView layoutSubtreeIfNeeded];
    [self resizeEditor];
    [self resizeResultRows];
}

- (void)resizeResultRows {
    CGFloat width = MAX(100, self.resultScroll.contentSize.width - 34);
    [self.resultButtons enumerateObjectsUsingBlock:^(NSButton *button, NSUInteger index, BOOL *stop) {
        (void)stop;
        NSRect bounds = [self.rewrites[index] boundingRectWithSize:NSMakeSize(width, CGFLOAT_MAX)
            options:NSStringDrawingUsesLineFragmentOrigin | NSStringDrawingUsesFontLeading
            attributes:@{NSFontAttributeName: button.font}];
        self.resultHeights[index].constant = MAX(44, ceil(NSHeight(bounds)) + 22);
    }];
}

- (void)copyRewrite:(NSButton *)button {
    NSInteger index = button.tag;
    if (index < 0 || index >= (NSInteger)self.rewrites.count) return;
    NSPasteboard *clipboard = NSPasteboard.generalPasteboard;
    [clipboard clearContents];
    BOOL copied = [clipboard setString:self.rewrites[(NSUInteger)index] forType:NSPasteboardTypeString];
    self.status.stringValue = copied ? @"Copied to clipboard." : @"Couldn’t copy to the clipboard.";
}

- (void)showSettings:(id)sender {
    (void)sender;
    if (self.settings) return;

    self.settings = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 494, 270)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    self.settings.title = @"Settings";
    NSView *root = self.settings.contentView;

    self.providerMenu = Choices(@[@"OpenAI", @"Claude"]);
    [self.providerMenu selectItemAtIndex:self.provider];
    self.providerMenu.accessibilityLabel = @"API provider";
    NSMutableArray<NSString *> *counts = [NSMutableArray array];
    for (NSInteger count = 1; count <= 10; count++) [counts addObject:@(count).stringValue];
    self.countMenu = Choices(counts);
    [self.countMenu selectItemAtIndex:self.count - 1];
    self.countMenu.accessibilityLabel = @"Rewrites per request";

    NSMutableArray<NSView *> *rows = [NSMutableArray array];
    [rows addObject:Row(@[Label(@"API provider", 13, NSFontWeightMedium), Spacer(), self.providerMenu], 12)];
    [rows addObject:Row(@[Label(@"Rewrites per request", 13, NSFontWeightMedium), Spacer(), self.countMenu], 12)];
    NSMutableArray<NSSecureTextField *> *keyFields = [NSMutableArray array];
    for (NSInteger provider = 0; provider < 2; provider++) {
        NSString *name = [NSString stringWithFormat:@"%@ API key", ProviderName(provider)];
        NSSecureTextField *field = [[NSSecureTextField alloc] init];
        field.accessibilityLabel = name;
        [field.widthAnchor constraintGreaterThanOrEqualToConstant:170].active = YES;
        [keyFields addObject:field];
        NSButton *remove = [NSButton buttonWithTitle:@"Remove" target:self action:@selector(removeKey:)];
        remove.tag = provider;
        remove.accessibilityLabel = [NSString stringWithFormat:@"Remove %@ API key", ProviderName(provider)];
        [rows addObject:Row(@[Label(name, 13, NSFontWeightMedium), field, remove], 12)];
        [self refreshKeyField:field provider:provider];
    }
    self.keyFields = keyFields;

    self.settingsStatus = Label(@"API keys are stored in macOS Keychain.", 12, NSFontWeightRegular);
    self.settingsStatus.textColor = NSColor.secondaryLabelColor;
    self.settingsStatus.maximumNumberOfLines = 2;
    self.settingsStatus.lineBreakMode = NSLineBreakByWordWrapping;
    [rows addObject:self.settingsStatus];
    NSButton *cancel = [NSButton buttonWithTitle:@"Cancel" target:self action:@selector(closeSettings:)];
    cancel.keyEquivalent = @"\e";
    NSButton *save = [NSButton buttonWithTitle:@"Save" target:self action:@selector(saveSettings:)];
    save.keyEquivalent = @"\r";
    [rows addObject:Row(@[Spacer(), cancel, save], 8)];

    [rows enumerateObjectsUsingBlock:^(NSView *row, NSUInteger index, BOOL *stop) {
        (void)stop;
        row.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:row];
        [NSLayoutConstraint activateConstraints:@[
            [row.leadingAnchor constraintEqualToAnchor:root.leadingAnchor constant:20],
            [row.trailingAnchor constraintEqualToAnchor:root.trailingAnchor constant:-20],
            [row.topAnchor constraintEqualToAnchor:root.topAnchor constant:18 + index * 38],
        ]];
    }];
    [self.window beginSheet:self.settings completionHandler:nil];
}

- (void)refreshKeyField:(NSSecureTextField *)field provider:(NSInteger)provider {
    OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)KeyQuery(provider), NULL);
    field.stringValue = @"";
    field.placeholderString = status == errSecSuccess ? @"Saved · enter to replace" : @"Enter API key";
}

- (void)removeKey:(NSButton *)button {
    OSStatus status = SecItemDelete((__bridge CFDictionaryRef)KeyQuery(button.tag));
    if (status == errSecSuccess || status == errSecItemNotFound) {
        [self refreshKeyField:self.keyFields[(NSUInteger)button.tag] provider:button.tag];
        self.settingsStatus.stringValue = [NSString stringWithFormat:@"%@ API key removed.", ProviderName(button.tag)];
    } else {
        self.settingsStatus.stringValue = @"Keychain couldn’t remove the API key.";
    }
}

- (void)saveSettings:(id)sender {
    (void)sender;
    [self.settings makeFirstResponder:nil];
    NSArray<NSString *> *keys = @[Trim(self.keyFields[0].stringValue), Trim(self.keyFields[1].stringValue)];
    NSCharacterSet *invalid = [[NSCharacterSet characterSetWithRange:NSMakeRange(33, 94)] invertedSet];
    for (NSString *key in keys) {
        if (key.length > 2048 || [key rangeOfCharacterFromSet:invalid].location != NSNotFound) {
            self.settingsStatus.stringValue = @"Enter an API key without spaces or line breaks.";
            return;
        }
    }
    for (NSInteger provider = 0; provider < 2; provider++) {
        NSString *key = keys[(NSUInteger)provider];
        if (!key.length) continue;
        if (SaveKey(provider, key) != errSecSuccess) {
            self.settingsStatus.stringValue = [NSString stringWithFormat:@"Keychain couldn’t save the %@ API key.", ProviderName(provider)];
            return;
        }
        [self refreshKeyField:self.keyFields[(NSUInteger)provider] provider:provider];
    }

    [NSUserDefaults.standardUserDefaults setInteger:self.providerMenu.indexOfSelectedItem forKey:ProviderPreference];
    [NSUserDefaults.standardUserDefaults setInteger:self.countMenu.indexOfSelectedItem + 1 forKey:CountPreference];
    if (!self.inFlight) [self showReadyStatus];
    [self closeSettings:nil];
}

- (void)closeSettings:(id)sender {
    (void)sender;
    [self.window endSheet:self.settings];
    self.settings = nil;
    self.keyFields = nil;
    self.settingsStatus = nil;
    self.providerMenu = nil;
    self.countMenu = nil;
}
@end

int rephrase_run(void) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        RephraseApp *delegate = [[RephraseApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}

int rephrase_native_check(void) {
    @autoreleasepool {
        NSString *sentence = @"She said \"Bonjour\".\n你好。";
        NSDictionary *openAI = ParseJSON(RequestBody(0, 2, 2, sentence));
        NSDictionary *claude = ParseJSON(RequestBody(1, 3, 2, sentence));
        NSDictionary *schema = openAI[@"text"][@"format"][@"schema"];
        if (![openAI[@"input"] isEqual:sentence] ||
            ![claude[@"messages"][0][@"content"] isEqual:sentence] ||
            ![schema isEqual:claude[@"output_config"][@"format"][@"schema"]] ||
            RequestBody(0, 2, 2, @" ") != nil) {
            return 1;
        }

        NSArray *expected = @[@"The first option.", @"The second option."];
        NSString *modelJSON = @"{\"rewrites\":[\" The first option. \",\"The second option.\"]}";
        NSDictionary *responses[] = {
            @{@"status": @"completed", @"output": @[
                @{@"type": @"reasoning"}, @{@"type": @"message", @"content": @[@{@"type": @"output_text", @"text": modelJSON}]}
            ]},
            @{@"stop_reason": @"end_turn", @"content": @[@{@"type": @"text", @"text": modelJSON}]},
        };
        for (NSInteger provider = 0; provider < 2; provider++) {
            NSData *response = [NSJSONSerialization dataWithJSONObject:responses[provider] options:0 error:NULL];
            if (![ReadRewrites(response, provider, 2) isEqual:expected] || ReadRewrites(response, provider, 3)) {
                return 2;
            }
        }
        NSData *quota = [@"{\"error\":{\"code\":\"credit_balance_exhausted\"}}" dataUsingEncoding:NSUTF8StringEncoding];
        NSData *rate = [@"{\"error\":{\"code\":null,\"type\":\"rate_limit_exceeded\"}}" dataUsingEncoding:NSUTF8StringEncoding];
        if (![RequestError(429, nil, 0, quota) containsString:@"credits are exhausted"] ||
            ![RequestError(429, nil, 0, rate) containsString:@"temporarily rate-limited"] ||
            ![RequestError(429, nil, 0, nil) containsString:@"HTTP 429"]) return 3;
    }
    printf("Both provider request and response fixtures passed.\n");
    return 0;
}
