import 'dart:async';

import 'package:flutter/gestures.dart';
import 'package:flutter/material.dart';
import 'package:flutter_hbb/common.dart';
import 'package:flutter_hbb/common/widgets/login.dart';
import 'package:flutter_hbb/consts.dart';
import 'package:flutter_hbb/mobile/widgets/dialog.dart' show showServerSettings;
import 'package:flutter_hbb/models/platform_model.dart';
import 'package:get/get.dart';

/// Chooses the server this client uses, beside "Control Remote Desktop". The change applies at
/// once: the host re-registers by itself and open sessions stay up.
class ServerModeSwitch extends StatefulWidget {
  /// Width of the card beside the ID box.
  static const double width = 220;

  /// One row of choices, for a window too narrow for the card.
  final bool compact;

  const ServerModeSwitch({Key? key, this.compact = false}) : super(key: key);

  static bool get available =>
      !isWeb &&
      !bind.isDisableSettings() &&
      bind.mainGetBuildinOption(key: kOptionHideServerSetting) != 'Y';

  @override
  State<ServerModeSwitch> createState() => _ServerModeSwitchState();
}

class _ServerModeSwitchState extends State<ServerModeSwitch> {
  String _mode = bind.mainGetCommonSync(key: 'server-mode');
  bool _changing = false;
  Timer? _timer;

  @override
  void initState() {
    super.initState();
    // The mode also changes from the settings page and the command line.
    _timer = Timer.periodic(const Duration(seconds: 1), (_) => _refresh());
  }

  @override
  void dispose() {
    _timer?.cancel();
    super.dispose();
  }

  void _refresh() {
    if (_changing || !mounted) return;
    final mode = bind.mainGetCommonSync(key: 'server-mode');
    if (mode != _mode) {
      setState(() => _mode = mode);
      unawaited(gFFI.userModel.onServerChanged());
    }
  }

  void _editCustom() => showServerSettings(gFFI.dialogManager, (_) {
        _refresh();
      });

  Future<void> _change(String to) async {
    if (_changing || to == _mode) return;
    if (to == 'custom' &&
        bind.mainGetCommonSync(key: 'has-custom-server') != 'Y') {
      // Nothing to switch to yet. Saving the dialog switches.
      _editCustom();
      return;
    }
    setState(() => _changing = true);
    try {
      await bind.mainSetCommon(key: 'server-mode', value: to);
      unawaited(gFFI.userModel.onServerChanged());
    } finally {
      _changing = false;
      _refresh();
      if (mounted) setState(() {});
    }
    // The official server refuses most connections from a client that is not logged in.
    if (to == 'public' &&
        _mode == 'public' &&
        !bind.isDisableAccount() &&
        bind.mainGetLocalOption(key: 'access_token').isEmpty) {
      loginDialog();
    }
  }

  Widget _option(String value, String title) {
    final selected = _mode == value;
    final theme = Theme.of(context);
    final compact = widget.compact;
    return Semantics(
      button: true,
      selected: selected,
      child: InkWell(
        borderRadius: BorderRadius.circular(8),
        onTap: _changing ? null : () => _change(value),
        child: Container(
          padding: EdgeInsets.symmetric(
            horizontal: 10,
            vertical: compact ? 5 : 7,
          ),
          decoration: BoxDecoration(
            borderRadius: BorderRadius.circular(8),
            color: selected ? MyTheme.accent.withOpacity(0.12) : null,
            border: Border.all(
              color: selected ? MyTheme.accent : theme.dividerColor,
            ),
          ),
          child: Row(
            mainAxisSize: compact ? MainAxisSize.min : MainAxisSize.max,
            children: [
              Icon(
                selected
                    ? Icons.radio_button_checked
                    : Icons.radio_button_unchecked,
                size: 15,
                color: selected ? MyTheme.accent : theme.hintColor,
              ),
              const SizedBox(width: 7),
              Flexible(
                child: Text(
                  translate(title),
                  maxLines: 1,
                  overflow: TextOverflow.ellipsis,
                  style: const TextStyle(fontSize: 13),
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }

  Widget _help(BuildContext context) => Tooltip(
        // Plain `message` text would run in one line across the whole window.
        richMessage: WidgetSpan(
          child: ConstrainedBox(
            constraints: const BoxConstraints(maxWidth: 320),
            child: Text(
              translate('server_mode_tip').replaceAll('\n', '\n\n'),
              style: TextStyle(
                  fontSize: 12,
                  height: 1.4,
                  color: Theme.of(context).textTheme.bodyMedium?.color),
            ),
          ),
        ),
        padding: const EdgeInsets.all(12),
        decoration: BoxDecoration(
          color: Theme.of(context).cardColor,
          borderRadius: BorderRadius.circular(8),
          border: Border.all(color: Theme.of(context).dividerColor),
        ),
        waitDuration: const Duration(milliseconds: 200),
        child: Icon(
          Icons.help_outline_outlined,
          size: 16,
          color:
              Theme.of(context).textTheme.titleLarge?.color?.withOpacity(0.5),
        ),
      );

  /// What the user has to know or do about the server in use, if anything.
  Widget _notice() => Obx(() {
        final loggedIn = gFFI.userModel.userName.value.isNotEmpty;
        final String text, action;
        final VoidCallback onTap;
        if (_mode == 'public' && !loggedIn && !bind.isDisableAccount()) {
          text = translate('official_server_login_tip');
          action = translate('Login');
          onTap = () => loginDialog();
        } else if (_mode == 'custom') {
          text = translate('custom_server_in_use_tip');
          action = translate('Edit');
          onTap = _editCustom;
        } else {
          return const Offstage();
        }
        return _NoticeText(
          text: text,
          action: action,
          onTap: onTap,
        ).marginOnly(top: 8);
      });

  @override
  Widget build(BuildContext context) {
    final options = [
      _option('builtin', 'Self-hosted server (default)'),
      _option('public', 'Official server (emergency)'),
      _option('custom', 'Custom server'),
    ];
    if (widget.compact) {
      return Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          Wrap(
            spacing: 6,
            runSpacing: 6,
            crossAxisAlignment: WrapCrossAlignment.center,
            children: [...options, _help(context)],
          ),
          _notice(),
        ],
      );
    }
    return Container(
      width: ServerModeSwitch.width,
      padding: const EdgeInsets.all(14),
      decoration: BoxDecoration(
        borderRadius: const BorderRadius.all(Radius.circular(13)),
        border: Border.all(color: Theme.of(context).colorScheme.background),
      ),
      child: Column(
        mainAxisSize: MainAxisSize.min,
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(
            children: [
              Text(
                translate('Server'),
                style: const TextStyle(
                  fontSize: 14,
                  fontWeight: FontWeight.w500,
                ),
              ),
              const SizedBox(width: 4),
              _help(context),
            ],
          ),
          for (final option in options) option.marginOnly(top: 7),
          _notice(),
        ],
      ),
    );
  }
}

class _NoticeText extends StatefulWidget {
  final String text;
  final String action;
  final VoidCallback onTap;

  const _NoticeText({
    Key? key,
    required this.text,
    required this.action,
    required this.onTap,
  }) : super(key: key);

  @override
  State<_NoticeText> createState() => _NoticeTextState();
}

class _NoticeTextState extends State<_NoticeText> {
  late final _recognizer = TapGestureRecognizer()..onTap = () => widget.onTap();

  @override
  void dispose() {
    _recognizer.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Text.rich(
      TextSpan(
        children: [
          TextSpan(text: '${widget.text} '),
          TextSpan(
            text: widget.action,
            style: const TextStyle(
              color: MyTheme.accent,
              decoration: TextDecoration.underline,
            ),
            recognizer: _recognizer,
          ),
        ],
      ),
      style: const TextStyle(fontSize: 12, height: 1.4),
    );
  }
}
