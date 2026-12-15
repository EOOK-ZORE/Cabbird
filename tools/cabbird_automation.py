"""Single bundled entry point; only the selected bot is loaded at runtime."""
import argparse
from pathlib import Path
import sys
import traceback


def main():
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument('--task', choices=('release', 'craft'), required=True)
    args, remaining = parser.parse_known_args()
    sys.argv = [sys.argv[0], *remaining]
    result = None
    if '--result' in remaining:
        result = Path(remaining[remaining.index('--result') + 1])
    try:
        if args.task == 'release':
            from release_bot import release_bot as bot
        else:
            from craft_bot import craft_bot as bot
        bot.main()
    except Exception as error:
        traceback.print_exc()
        if result:
            result.write_text('fail|config:' + str(error), encoding='utf-8')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
